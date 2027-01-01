// Orca: WipeTower2 for all non bbl printers, support all MMU device and toolchanger.
#include "WipeTower2.hpp"

#include <cassert>
#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>
#include <numeric>
#include <memory>
#include <limits>
#include <sstream>
#include <iomanip>

#include "ClipperUtils.hpp"
#include "GCodeProcessor.hpp"
#include "BoundingBox.hpp"
#include "LocalesUtils.hpp"
#include "Geometry.hpp"
#include "PrintConfig.hpp"
#include "Config.hpp"
#include "Surface.hpp"
#include "Fill/FillRectilinear.hpp"
#include "GCodeWriter.hpp"
#include "WipeTowerInterface.hpp"
#include "WipeTowerBands.hpp"
#include "PreCoolingInjector.hpp" // Edge (tower cool phase 3): PreCooling::extruder_variant_value()
#include "MinLayerTimePause.hpp"  // Edge (consistent layer time PR 5): MinLayerTimePause::shuttle()
#include "../ConsistentLayerTime.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/log/trivial.hpp>

namespace Slic3r {

constexpr float         flat_iron_speed                = 10.f * 60.f;
static const double     wipe_tower_wall_infill_overlap = 0.0;
static constexpr double WIPE_TOWER_RESOLUTION          = 0.1;
static constexpr double WT_SIMPLIFY_TOLERANCE_SCALED   = 0.001f / SCALING_FACTOR_INTERNAL;
static constexpr int    arc_fit_size                   = 20;
static constexpr size_t LEGACY_NO_TOOL                 = static_cast<size_t>(std::numeric_limits<unsigned int>::max());
#define SCALED_WIPE_TOWER_RESOLUTION (WIPE_TOWER_RESOLUTION / SCALING_FACTOR_INTERNAL)
enum class LimitFlow { None, LimitPrintFlow, LimitRammingFlow };
// Whether custom G-code sets pressure advance: Marlin M900, RepRapFirmware M572, Repetier M233, Klipper.
static bool gcode_sets_pressure_advance(const std::string& gcode)
{
    return boost::icontains(gcode, "M900") || boost::icontains(gcode, "M572") || boost::icontains(gcode, "M233") ||
           boost::icontains(gcode, "SET_PRESSURE_ADVANCE");
}

static const std::map<float, float> nozzle_diameter_to_nozzle_change_width{{0.2f, 0.5f}, {0.4f, 1.0f}, {0.6f, 1.2f}, {0.8f, 1.4f}};

inline bool is_no_tool_sentinel(size_t tool)
{
    return tool == LEGACY_NO_TOOL || tool == size_t(-1);
}

inline float align_round(float value, float base) { return std::round(value / base) * base; }

inline float align_ceil(float value, float base) { return std::ceil(value / base) * base; }

inline float align_floor(float value, float base) { return std::floor((value) / base) * base; }

constexpr size_t wipe_tower_stagger_slots = 17;

size_t WipeTower2::toolchange_entry_stagger_slot(bool enabled, size_t layer_idx, size_t toolchange_idx)
{
    if (!enabled)
        return 0;

    return (layer_idx * 7 + toolchange_idx * 5) % wipe_tower_stagger_slots;
}

float WipeTower2::toolchange_entry_stagger_offset(bool enabled, size_t layer_idx, size_t toolchange_idx, float line_spacing)
{
    if (!enabled || line_spacing <= 0.f)
        return 0.f;

    return float(toolchange_entry_stagger_slot(enabled, layer_idx, toolchange_idx)) * line_spacing;
}

float WipeTower2::stagger_offset_for(bool     enabled,
                                     size_t   layer_id,
                                     size_t   first_layer_idx,
                                     size_t   tc_idx_in_normal,
                                     bool     is_interface,
                                     float    line_spacing,
                                     float    required_depth,
                                     float    ramming_depth,
                                     float    line_width,
                                     bool     is_final_purge)
{
    // Shared by the wall-gap skip point and the purge start so the two cannot disagree.
    // Local-Z changes (tc_idx_in_normal == size_t(-1)) purge into their own reserve boxes.
    // The extra end-of-print layer (N1) either rams on the tower or unloads at object-top;
    // walking that start would move ramming off the planned box / mid-air path.
    if (!enabled || layer_id == first_layer_idx || is_interface || tc_idx_in_normal == size_t(-1) || is_final_purge)
        return 0.f;

    const float raw  = toolchange_entry_stagger_offset(true, layer_id, tc_idx_in_normal, line_spacing);
    const float room = std::max(0.f, required_depth - ramming_depth - 4.f * line_width);
    return std::min(raw, room);
}

static bool is_valid_gcode(const std::string& gcode)
{
    int  str_size    = gcode.size();
    int  start_index = 0;
    int  end_index   = 0;
    bool is_valid    = false;
    while (end_index < str_size) {
        if (gcode[end_index] != '\n') {
            end_index++;
            continue;
        }

        if (end_index > start_index) {
            std::string line_str = gcode.substr(start_index, end_index - start_index);
            line_str.erase(0, line_str.find_first_not_of(" "));
            line_str.erase(line_str.find_last_not_of(" ") + 1);
            if (!line_str.empty() && line_str[0] != ';') {
                is_valid = true;
                break;
            }
        }

        start_index = end_index + 1;
        end_index   = start_index;
    }

    return is_valid;
}

Polygon chamfer_polygon(Polygon& polygon, double chamfer_dis = 2., double angle_tol = 30. / 180. * PI)
{
    if (polygon.points.size() < 3)
        return polygon;
    Polygon res;
    res.points.reserve(polygon.points.size() * 2);
    int    mod           = polygon.points.size();
    double cos_angle_tol = abs(std::cos(angle_tol));

    for (int i = 0; i < polygon.points.size(); i++) {
        Vec2d  a      = unscaled(polygon.points[(i - 1 + mod) % mod]);
        Vec2d  b      = unscaled(polygon.points[i]);
        Vec2d  c      = unscaled(polygon.points[(i + 1) % mod]);
        double ab_len = (a - b).norm();
        double bc_len = (b - c).norm();
        Vec2d  ab     = (b - a) / ab_len;
        Vec2d  bc     = (c - b) / bc_len;
        assert(ab_len != 0);
        assert(bc_len != 0);
        float cosangle = ab.dot(bc);
        // std::cout << " angle " << acos(cosangle) << " cosangle " << cosangle << std::endl;
        // std::cout << " ab_len " << ab_len << " bc_len " << bc_len << std::endl;
        if (abs(cosangle) < cos_angle_tol) {
            float real_chamfer_dis = std::min({chamfer_dis, ab_len / 2.1, bc_len / 2.1}); // 2.1 to ensure the points do not coincide
            Vec2d left             = b - ab * real_chamfer_dis;
            Vec2d right            = b + bc * real_chamfer_dis;
            res.points.push_back(scaled(left));
            res.points.push_back(scaled(right));
        } else
            res.points.push_back(polygon.points[i]);
    }
    res.points.shrink_to_fit();
    return res;
}

Polygon rounding_polygon(Polygon& polygon, double rounding = 2., double angle_tol = 30. / 180. * PI)
{
    if (polygon.points.size() < 3)
        return polygon;
    Polygon res;
    res.points.reserve(polygon.points.size() * 2);
    int    mod           = polygon.points.size();
    double cos_angle_tol = abs(std::cos(angle_tol));

    for (int i = 0; i < polygon.points.size(); i++) {
        Vec2d  a      = unscaled(polygon.points[(i - 1 + mod) % mod]);
        Vec2d  b      = unscaled(polygon.points[i]);
        Vec2d  c      = unscaled(polygon.points[(i + 1) % mod]);
        double ab_len = (a - b).norm();
        double bc_len = (b - c).norm();
        Vec2d  ab     = (b - a) / ab_len;
        Vec2d  bc     = (c - b) / bc_len;
        assert(ab_len != 0);
        assert(bc_len != 0);
        float cosangle = ab.dot(bc);
        cosangle       = std::clamp(cosangle, -1.f, 1.f);
        bool is_ccw    = cross2(ab, bc) > 0;
        if (abs(cosangle) < cos_angle_tol) {
            float real_rounding_dis = std::min({rounding, ab_len / 2.1, bc_len / 2.1}); // 2.1 to ensure the points do not coincide
            Vec2d left              = b - ab * real_rounding_dis;
            Vec2d right             = b + bc * real_rounding_dis;
            // Point r_left            = scaled(left);
            // Point r_right            = scaled(right);
            // std::cout << " r_left  " << r_left[0] << " " << r_left[1] << std::endl;
            // std::cout << " r_right  " << r_right[0] << " " << r_right[1] << std::endl;
            {
                float half_angle = std::acos(cosangle) / 2.f;
                // std::cout << " half_angle  " << cos(half_angle) << std::endl;

                Vec2d dir  = (right - left).normalized();
                dir        = Vec2d{-dir[1], dir[0]};
                dir        = is_ccw ? dir : -dir;
                double dis = real_rounding_dis / sin(half_angle);
                // std::cout << " dis  " << dis << std::endl;

                Vec2d      center = b + dir * dis;
                double     radius = (left - center).norm();
                ArcSegment arc(scaled(center), scaled(radius), scaled(left), scaled(right),
                               is_ccw ? ArcDirection::Arc_Dir_CCW : ArcDirection::Arc_Dir_CW);
                int        n = arc_fit_size;
                // std::cout << "start  " << arc.start_point[0] << " " << arc.start_point[1] << std::endl;
                // std::cout << "end  " << arc.end_point[0] << " " << arc.end_point[1] << std::endl;
                // std::cout << "start angle   " << arc.polar_start_theta << " end angle " << arc.polar_end_theta << std::endl;
                for (int j = 0; j < n; j++) {
                    float cur_angle = arc.polar_start_theta + (float) j / n * arc.angle_radians;
                    // std::cout << " cur_angle " << cur_angle << std::endl;
                    if (cur_angle > 2 * PI)
                        cur_angle -= 2 * PI;
                    else if (cur_angle < 0)
                        cur_angle += 2 * PI;
                    Point tmp = arc.center + Point{arc.radius * std::cos(cur_angle), arc.radius * std::sin(cur_angle)};
                    // std::cout << "j = " << j << std::endl;
                    // std::cout << "tmp  = " << tmp[0]<<" "<<tmp[1] << std::endl;
                    res.points.push_back(tmp);
                }
            }
            res.points.push_back(scaled(right));
        } else
            res.points.push_back(polygon.points[i]);
    }
    res.remove_duplicate_points();
    res.points.shrink_to_fit();
    return res;
}

Polygon rounding_rectangle(Polygon& polygon, double rounding = 2., double angle_tol = 30. / 180. * PI)
{
    if (polygon.points.size() < 3)
        return polygon;
    Polygon res;
    res.points.reserve(polygon.points.size() * 2);
    int    mod           = polygon.points.size();
    double cos_angle_tol = abs(std::cos(angle_tol));

    for (int i = 0; i < polygon.points.size(); i++) {
        Vec2d  a      = unscaled(polygon.points[(i - 1 + mod) % mod]);
        Vec2d  b      = unscaled(polygon.points[i]);
        Vec2d  c      = unscaled(polygon.points[(i + 1) % mod]);
        double ab_len = (a - b).norm();
        double bc_len = (b - c).norm();
        Vec2d  ab     = (b - a) / ab_len;
        Vec2d  bc     = (c - b) / bc_len;
        assert(ab_len != 0);
        assert(bc_len != 0);
        float cosangle = ab.dot(bc);
        cosangle       = std::clamp(cosangle, -1.f, 1.f);
        bool is_ccw    = cross2(ab, bc) > 0;
        if (abs(cosangle) < cos_angle_tol) {
            float real_rounding_dis = std::min({rounding, ab_len / 2.1, bc_len / 2.1}); // 2.1 to ensure the points do not coincide
            Vec2d left              = b - ab * real_rounding_dis;
            Vec2d right             = b + bc * real_rounding_dis;
            // Point r_left            = scaled(left);
            // Point r_right           = scaled(right);
            //  std::cout << " r_left  " << r_left[0] << " " << r_left[1] << std::endl;
            //  std::cout << " r_right  " << r_right[0] << " " << r_right[1] << std::endl;
            {
                Vec2d      center = b;
                double     radius = real_rounding_dis;
                ArcSegment arc(scaled(center), scaled(radius), scaled(left), scaled(right),
                               is_ccw ? ArcDirection::Arc_Dir_CCW : ArcDirection::Arc_Dir_CW);
                int        n = arc_fit_size;
                // std::cout << "start  " << arc.start_point[0] << " " << arc.start_point[1] << std::endl;
                // std::cout << "end  " << arc.end_point[0] << " " << arc.end_point[1] << std::endl;
                // std::cout << "start angle   " << arc.polar_start_theta << " end angle " << arc.polar_end_theta << std::endl;
                for (int j = 0; j < n; j++) {
                    float cur_angle = arc.polar_start_theta + (float) j / n * arc.angle_radians;
                    // std::cout << " cur_angle " << cur_angle << std::endl;
                    if (cur_angle > 2 * PI)
                        cur_angle -= 2 * PI;
                    else if (cur_angle < 0)
                        cur_angle += 2 * PI;
                    Point tmp = arc.center + Point{arc.radius * std::cos(cur_angle), arc.radius * std::sin(cur_angle)};
                    // std::cout << "j = " << j << std::endl;
                    // std::cout << "tmp  = " << tmp[0]<<" "<<tmp[1] << std::endl;
                    res.points.push_back(tmp);
                }
            }
            res.points.push_back(scaled(right));
        } else
            res.points.push_back(polygon.points[i]);
    }
    res.points.shrink_to_fit();
    return res;
}

std::pair<bool, Vec2f> ray_intersetion_line(const Vec2f& a, const Vec2f& v1, const Vec2f& b, const Vec2f& c)
{
    const Vec2f v2    = c - b;
    double      denom = cross2(v1, v2);
    if (fabs(denom) < EPSILON)
        return {false, Vec2f(0, 0)};
    const Vec2f v12    = (a - b);
    double      nume_a = cross2(v2, v12);
    double      nume_b = cross2(v1, v12);
    double      t1     = nume_a / denom;
    double      t2     = nume_b / denom;
    if (t1 >= 0 && t2 >= 0 && t2 <= 1.) {
        // Get the intersection point.
        Vec2f res = a + t1 * v1;
        return std::pair<bool, Vec2f>(true, res);
    }
    return std::pair<bool, Vec2f>(false, Vec2f{0, 0});
}
Polygon scale_polygon(const std::vector<Vec2f>& points)
{
    Polygon res;
    for (const auto& p : points)
        res.points.push_back(scaled(p));
    return res;
}
std::vector<Vec2f> unscale_polygon(const Polygon& polygon)
{
    std::vector<Vec2f> res;
    for (const auto& p : polygon.points)
        res.push_back(unscaled<float>(p));
    return res;
}

Polygon generate_rectange(const Line& line, coord_t offset)
{
    Point p1 = line.a;
    Point p2 = line.b;

    double dx = p2.x() - p1.x();
    double dy = p2.y() - p1.y();

    double length = std::sqrt(dx * dx + dy * dy);

    double ux = dx / length;
    double uy = dy / length;

    double vx = -uy;
    double vy = ux;

    double ox = vx * offset;
    double oy = vy * offset;

    Points rect;
    rect.resize(4);
    rect[0] = {p1.x() + ox, p1.y() + oy};
    rect[1] = {p1.x() - ox, p1.y() - oy};
    rect[2] = {p2.x() - ox, p2.y() - oy};
    rect[3] = {p2.x() + ox, p2.y() + oy};
    Polygon poly(rect);
    return poly;
};

struct Segment
{
    Vec2f      start;
    Vec2f      end;
    bool       is_arc = false;
    ArcSegment arcsegment;
    Segment(const Vec2f& s, const Vec2f& e) : start(s), end(e) {}
    bool is_valid() const { return start.y() < end.y(); }
};

std::vector<Segment> remove_points_from_segment(const Segment& segment, const std::vector<Vec2f>& skip_points, double range)
{
    std::vector<Segment> result;
    result.push_back(segment);
    float x = segment.start.x();

    for (const Vec2f& point : skip_points) {
        std::vector<Segment> newResult;
        for (const auto& seg : result) {
            if (point.y() + range <= seg.start.y() || point.y() - range >= seg.end.y()) {
                newResult.push_back(seg);
            } else {
                if (point.y() - range > seg.start.y()) {
                    newResult.push_back(Segment(Vec2f(x, seg.start.y()), Vec2f(x, point.y() - range)));
                }
                if (point.y() + range < seg.end.y()) {
                    newResult.push_back(Segment(Vec2f(x, point.y() + range), Vec2f(x, seg.end.y())));
                }
            }
        }

        result = newResult;
    }

    result.erase(std::remove_if(result.begin(), result.end(), [](const Segment& seg) { return !seg.is_valid(); }), result.end());
    return result;
}

struct IntersectionInfo
{
    Vec2f pos;
    int   idx;
    int   pair_idx; // gap_pair idx
    float dis_from_idx;
    bool  is_forward;
};

struct PointWithFlag
{
    Vec2f pos;
    int   pair_idx; // gap_pair idx
    bool  is_forward;
};
IntersectionInfo move_point_along_polygon(
    const std::vector<Vec2f>& points, const Vec2f& startPoint, int startIdx, float offset, bool forward, int pair_idx)
{
    float            remainingDistance = offset;
    IntersectionInfo res;
    int              mod = points.size();
    if (forward) {
        int next = (startIdx + 1) % mod;
        remainingDistance -= (points[next] - startPoint).norm();
        if (remainingDistance <= 0) {
            res.idx          = startIdx;
            res.pos          = startPoint + (points[next] - startPoint).normalized() * offset;
            res.pair_idx     = pair_idx;
            res.dis_from_idx = (points[startIdx] - res.pos).norm();
            return res;
        } else {
            for (int i = (startIdx + 1) % mod; i != startIdx; i = (i + 1) % mod) {
                float segmentLength = (points[(i + 1) % mod] - points[i]).norm();
                if (remainingDistance <= segmentLength) {
                    float ratio      = remainingDistance / segmentLength;
                    res.idx          = i;
                    res.pos          = points[i] + ratio * (points[(i + 1) % mod] - points[i]);
                    res.dis_from_idx = remainingDistance;
                    res.pair_idx     = pair_idx;
                    return res;
                }
                remainingDistance -= segmentLength;
            }
            res.idx          = (startIdx - 1 + mod) % mod;
            res.pos          = points[startIdx];
            res.pair_idx     = pair_idx;
            res.dis_from_idx = (res.pos - points[res.idx]).norm();
        }
    } else {
        int next = (startIdx + 1) % mod;
        remainingDistance -= (points[startIdx] - startPoint).norm();
        if (remainingDistance <= 0) {
            res.idx          = startIdx;
            res.pos          = startPoint - (points[next] - points[startIdx]).normalized() * offset;
            res.dis_from_idx = (res.pos - points[startIdx]).norm();
            res.pair_idx     = pair_idx;
            return res;
        }
        for (int i = (startIdx - 1 + mod) % mod; i != startIdx; i = (i - 1 + mod) % mod) {
            float segmentLength = (points[(i + 1) % mod] - points[i]).norm();
            if (remainingDistance <= segmentLength) {
                float ratio      = remainingDistance / segmentLength;
                res.idx          = i;
                res.pos          = points[(i + 1) % mod] - ratio * (points[(i + 1) % mod] - points[i]);
                res.dis_from_idx = segmentLength - remainingDistance;
                res.pair_idx     = pair_idx;
                return res;
            }
            remainingDistance -= segmentLength;
        }
        res.idx          = startIdx;
        res.pos          = points[res.idx];
        res.pair_idx     = pair_idx;
        res.dis_from_idx = 0;
    }
    return res;
};

void insert_points(std::vector<PointWithFlag>& pl, int idx, Vec2f pos, int pair_idx, bool is_forward)
{
    int   next = (idx + 1) % pl.size();
    Vec2f pos1 = pl[idx].pos;
    Vec2f pos2 = pl[next].pos;
    if ((pos - pos1).squaredNorm() < EPSILON) {
        pl[idx].pair_idx   = pair_idx;
        pl[idx].is_forward = is_forward;
    } else if ((pos - pos2).squaredNorm() < EPSILON) {
        pl[next].pair_idx   = pair_idx;
        pl[next].is_forward = is_forward;
    } else {
        pl.insert(pl.begin() + idx + 1, PointWithFlag{pos, pair_idx, is_forward});
    }
}

Polylines remove_points_from_polygon(
    const Polygon& polygon, const std::vector<Vec2f>& skip_points, double range, bool is_left, Polygon& insert_skip_pg)
{
    assert(polygon.size() > 2);
    Polylines                     result;
    std::vector<PointWithFlag>    new_pl; // add intersection points for gaps, where bool indicates whether it's a gap point.
    std::vector<IntersectionInfo> inter_info;
    Vec2f                         ray          = is_left ? Vec2f(-1, 0) : Vec2f(1, 0);
    auto                          polygon_box  = get_extents(polygon);
    Point                         anchor_point = is_left ? Point{polygon_box.max[0], polygon_box.min[1]} : polygon_box.min; // rd:ld
    std::vector<Vec2f>            points;
    {
        points.reserve(polygon.points.size());
        int      idx      = polygon.closest_point_index(anchor_point);
        Polyline tmp_poly = polygon.split_at_index(idx);
        for (auto& p : tmp_poly)
            points.push_back(unscale(p).cast<float>());
        points.pop_back();
    }

    for (int i = 0; i < skip_points.size(); i++) {
        for (int j = 0; j < points.size(); j++) {
            Vec2f& p1                  = points[j];
            Vec2f& p2                  = points[(j + 1) % points.size()];
            auto [is_inter, inter_pos] = ray_intersetion_line(skip_points[i], ray, p1, p2);
            if (is_inter) {
                IntersectionInfo forward  = move_point_along_polygon(points, inter_pos, j, range, true, i);
                IntersectionInfo backward = move_point_along_polygon(points, inter_pos, j, range, false, i);
                backward.is_forward       = false;
                forward.is_forward        = true;
                inter_info.push_back(backward);
                inter_info.push_back(forward);
                break;
            }
        }
    }

    // insert point to new_pl
    for (const auto& p : points)
        new_pl.push_back({p, -1});
    std::sort(inter_info.begin(), inter_info.end(), [](const IntersectionInfo& lhs, const IntersectionInfo& rhs) {
        if (rhs.idx == lhs.idx)
            return lhs.dis_from_idx < rhs.dis_from_idx;
        return lhs.idx < rhs.idx;
    });
    for (int i = inter_info.size() - 1; i >= 0; i--) {
        insert_points(new_pl, inter_info[i].idx, inter_info[i].pos, inter_info[i].pair_idx, inter_info[i].is_forward);
    }

    {
        // set insert_pg for wipe_path
        for (auto& p : new_pl)
            insert_skip_pg.points.push_back(scaled(p.pos));
    }

    int      beg  = 0;
    bool     skip = true;
    int      i    = beg;
    Polyline pl;

    do {
        if (skip || new_pl[i].pair_idx == -1) {
            pl.points.push_back(scaled(new_pl[i].pos));
            i    = (i + 1) % new_pl.size();
            skip = false;
        } else {
            if (!pl.points.empty()) {
                pl.points.push_back(scaled(new_pl[i].pos));
                result.push_back(pl);
                pl.points.clear();
            }
            int left = new_pl[i].pair_idx;
            int j    = (i + 1) % new_pl.size();
            while (j != beg && new_pl[j].pair_idx != left) {
                if (new_pl[j].pair_idx != -1 && !new_pl[j].is_forward)
                    left = new_pl[j].pair_idx;
                j = (j + 1) % new_pl.size();
            }
            i    = j;
            skip = true;
        }
    } while (i != beg);

    if (!pl.points.empty()) {
        if (new_pl[i].pair_idx == -1)
            pl.points.push_back(scaled(new_pl[i].pos));
        result.push_back(pl);
    }
    return result;
}

Polylines contrust_gap_for_skip_points(
    const Polygon& polygon, const std::vector<Vec2f>& skip_points, float wt_width, float gap_length, Polygon& insert_skip_polygon)
{
    if (skip_points.empty()) {
        insert_skip_polygon = polygon;
        return Polylines{to_polyline(polygon)};
    }
    bool        is_left = false;
    const auto& pt      = skip_points.front();
    if (abs(pt.x()) < wt_width / 2.f) {
        is_left = true;
    }
    return remove_points_from_polygon(polygon, skip_points, gap_length, is_left, insert_skip_polygon);
};

// remove_points_from_polygon() with a ray direction per point, taking the NEAREST crossing along
// each ray. The legacy code casts every ray the way the first point's goes and takes the first
// crossing in wall order, which is right for the rectangle wall it was written for (a point on the
// wall is its own crossing) but not for a gap on the far side of a rib or cone wall. Only the tower
// interface gaps use this, so walls without them keep their legacy gaps exactly.
Polylines TowerInterface::cut_wall_gaps(const Polygon &polygon, const std::vector<TowerInterface::GapPoint> &gap_points, float gap_length,
                                        Polygon &insert_skip_pg)
{
    insert_skip_pg = Polygon();
    if (gap_points.empty() || polygon.size() < 3) {
        insert_skip_pg = polygon;
        return Polylines{ to_polyline(polygon) };
    }
    // The nearest crossing of a gap point's ray with the closed wall `pts`.
    auto nearest_crossing = [](const std::vector<Vec2f> &pts, const TowerInterface::GapPoint &g, int &seg, Vec2f &pos) {
        const Vec2f ray    = g.is_left ? Vec2f(-1, 0) : Vec2f(1, 0);
        float       best_t = std::numeric_limits<float>::max();
        seg                = -1;
        for (int j = 0; j < int(pts.size()); ++j) {
            auto [is_inter, inter_pos] = ray_intersetion_line(g.pos, ray, pts[j], pts[(j + 1) % pts.size()]);
            if (! is_inter)
                continue;
            const float t = (inter_pos - g.pos).norm();
            if (t < best_t) {
                best_t = t;
                seg    = j;
                pos    = inter_pos;
            }
        }
        return seg >= 0;
    };

    // Walk the wall from the vertex farthest from every gap, so that no gap straddles the start:
    // the piece assembly below assumes the first point is extruded.
    std::vector<Vec2f> points;
    {
        std::vector<Vec2f> raw;
        for (const Point &p : polygon.points)
            raw.push_back(unscale(p).cast<float>());
        std::vector<Vec2f> crossings;
        for (const TowerInterface::GapPoint &g : gap_points) {
            int   seg;
            Vec2f pos;
            if (nearest_crossing(raw, g, seg, pos))
                crossings.push_back(pos);
        }
        int   anchor    = 0;
        float best_dist = -1.f;
        for (int k = 0; k < int(raw.size()); ++k) {
            float d = std::numeric_limits<float>::max();
            for (const Vec2f &c : crossings)
                d = std::min(d, (raw[k] - c).norm());
            if (d > best_dist) {
                best_dist = d;
                anchor    = k;
            }
        }
        points.reserve(polygon.points.size());
        Polyline tmp_poly = polygon.split_at_index(anchor);
        for (const Point &p : tmp_poly)
            points.push_back(unscale(p).cast<float>());
        points.pop_back();
    }

    std::vector<IntersectionInfo> inter_info;
    for (int i = 0; i < int(gap_points.size()); ++i) {
        int   best_j;
        Vec2f best_pos;
        if (! nearest_crossing(points, gap_points[i], best_j, best_pos))
            continue;
        IntersectionInfo forward  = move_point_along_polygon(points, best_pos, best_j, gap_length, true, i);
        IntersectionInfo backward = move_point_along_polygon(points, best_pos, best_j, gap_length, false, i);
        backward.is_forward       = false;
        forward.is_forward        = true;
        inter_info.push_back(backward);
        inter_info.push_back(forward);
    }

    std::vector<PointWithFlag> new_pl;
    for (const Vec2f &p : points)
        new_pl.push_back({ p, -1 });
    std::sort(inter_info.begin(), inter_info.end(), [](const IntersectionInfo &lhs, const IntersectionInfo &rhs) {
        if (rhs.idx == lhs.idx)
            return lhs.dis_from_idx < rhs.dis_from_idx;
        return lhs.idx < rhs.idx;
    });
    for (int i = int(inter_info.size()) - 1; i >= 0; i--)
        insert_points(new_pl, inter_info[i].idx, inter_info[i].pos, inter_info[i].pair_idx, inter_info[i].is_forward);
    for (const PointWithFlag &p : new_pl)
        insert_skip_pg.points.push_back(scaled(p.pos));

    Polylines result;
    int       beg  = 0;
    bool      skip = true;
    int       i    = beg;
    Polyline  pl;
    do {
        if (skip || new_pl[i].pair_idx == -1) {
            pl.points.push_back(scaled(new_pl[i].pos));
            i    = (i + 1) % new_pl.size();
            skip = false;
        } else {
            if (! pl.points.empty()) {
                pl.points.push_back(scaled(new_pl[i].pos));
                result.push_back(pl);
                pl.points.clear();
            }
            int left = new_pl[i].pair_idx;
            int j    = (i + 1) % new_pl.size();
            while (j != beg && new_pl[j].pair_idx != left) {
                if (new_pl[j].pair_idx != -1 && ! new_pl[j].is_forward)
                    left = new_pl[j].pair_idx;
                j = (j + 1) % new_pl.size();
            }
            i    = j;
            skip = true;
        }
    } while (i != beg);
    if (! pl.points.empty()) {
        if (new_pl[i].pair_idx == -1)
            pl.points.push_back(scaled(new_pl[i].pos));
        result.push_back(pl);
    }
    return result;
}

Polygon generate_rectange_polygon(const Vec2f& wt_box_min, const Vec2f& wt_box_max)
{
    Polygon res;
    res.points.push_back(scaled(wt_box_min));
    res.points.push_back(scaled(Vec2f{wt_box_max[0], wt_box_min[1]}));
    res.points.push_back(scaled(wt_box_max));
    res.points.push_back(scaled(Vec2f{wt_box_min[0], wt_box_max[1]}));
    return res;
}

// Calculates length of extrusion line to extrude given volume
static float volume_to_length(float volume, float line_width, float layer_height)
{
    return std::max(0.f, volume / (layer_height * (line_width - layer_height * (1.f - float(M_PI) / 4.f))));
}

static float length_to_volume(float length, float line_width, float layer_height)
{
    return std::max(0.f, length * layer_height * (line_width - layer_height * (1.f - float(M_PI) / 4.f)));
}

class WipeTowerWriter2
{
public:
    WipeTowerWriter2(float                                              layer_height,
                     float                                              line_width,
                     GCodeFlavor                                        flavor,
                     const std::vector<WipeTower2::FilamentParameters>& filament_parameters,
                     bool                                               enable_arc_fitting,
                     const std::string&                                 printer_model)
        : m_current_pos(std::numeric_limits<float>::max(), std::numeric_limits<float>::max())
        , m_current_z(0.f)
        , m_current_feedrate(0.f)
        , m_layer_height(layer_height)
        , m_extrusion_flow(0.f)
        , m_preview_suppressed(false)
        , m_elapsed_time(0.f)
        , m_gcode_flavor(flavor)
        , m_filpar(filament_parameters)
        , m_printer_model(printer_model)
    {
        // ORCA: This class is only used by non BBL printers, so set the parameter appropriately.
        // This fixes an issue where the wipe tower was using BBL tags resulting in statistics for purging in the purge tower not being displayed.
        GCodeProcessor::s_IsBBLPrinter = false;
        // adds tag for analyzer:
        std::ostringstream str;
        str << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Height) << m_layer_height
            << "\n"; // don't rely on GCodeAnalyzer knowing the layer height - it knows nothing at priming
        str << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << ExtrusionEntity::role_to_string(erWipeTower) << "\n";
        m_gcode += str.str();
        change_analyzer_line_width(line_width);
    }

    WipeTowerWriter2& change_analyzer_line_width(float line_width)
    {
        // adds tag for analyzer:
        std::stringstream str;
        str << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Width) << line_width << "\n";
        m_gcode += str.str();
        return *this;
    }

    WipeTowerWriter2& set_initial_position(const Vec2f& pos, float width = 0.f, float depth = 0.f, float internal_angle = 0.f)
    {
        m_wipe_tower_width = width;
        m_wipe_tower_depth = depth;
        m_internal_angle   = internal_angle;
        m_start_pos        = this->rotate(pos);
        m_current_pos      = pos;
        return *this;
    }

    WipeTowerWriter2& set_position(const Vec2f& pos)
    {
        m_current_pos = pos;
        return *this;
    }

    WipeTowerWriter2& set_initial_tool(size_t tool)
    {
        m_current_tool = tool;
        return *this;
    }

    WipeTowerWriter2& set_z(float z)
    {
        m_current_z = z;
        return *this;
    }

    WipeTowerWriter2& set_extrusion_flow(float flow)
    {
        m_extrusion_flow = flow;
        return *this;
    }

    WipeTowerWriter2& set_y_shift(float shift)
    {
        m_current_pos.y() -= shift - m_y_shift;
        m_y_shift = shift;
        return (*this);
    }

    WipeTowerWriter2& disable_linear_advance()
    {
        if (m_gcode_flavor == gcfRepRapSprinter || m_gcode_flavor == gcfRepRapFirmware)
            m_gcode += (std::string("M572 D") + std::to_string(m_current_tool) + " S0\n");
        else if (m_gcode_flavor == gcfKlipper) {
            // m_gcode += "SET_PRESSURE_ADVANCE ADVANCE=0\n"; // Snapmaker U1

        }

        else
            m_gcode += "M900 K0\n";
        return *this;
    }

    WipeTowerWriter2& disable_linear_advance_value(float value = 0.0)
    {
        if (m_gcode_flavor == gcfRepRapSprinter || m_gcode_flavor == gcfRepRapFirmware)
            m_gcode += (std::string("M572 D") + std::to_string(m_current_tool) + " S" + Slic3r::float_to_string_decimal_point(value, 4) + "\n");
        else if (m_gcode_flavor == gcfKlipper) {
            m_gcode += "SET_PRESSURE_ADVANCE ADVANCE=" + Slic3r::float_to_string_decimal_point(value, 4) + "\n"; // Snapmaker U1
        }

        else
            m_gcode += "M900 K" + Slic3r::float_to_string_decimal_point(value, 4) + "\n";
        return *this;
    }

    WipeTowerWriter2& switch_filament_monitoring(bool enable)
    {
        m_gcode += flush_planner_queue_command(m_gcode_flavor);
        m_gcode += enable ? "M591 R\n" : "M591 S0\n";
        return *this;
    }

    // Suppress / resume G-code preview in Slic3r. Slic3r will have difficulty to differentiate the various
    // filament loading and cooling moves from normal extrusion moves. Therefore the writer
    // is asked to suppres output of some lines, which look like extrusions.
    WipeTowerWriter2& suppress_preview()
    {
        m_preview_suppressed = true;
        return *this;
    }
    WipeTowerWriter2& resume_preview()
    {
        m_preview_suppressed = false;
        return *this;
    }

    WipeTowerWriter2& feedrate(float f)
    {
        if (f != m_current_feedrate) {
            m_gcode += "G1" + set_format_F(f) + "\n";
            m_current_feedrate = f;
        }
        return *this;
    }

    // Edge (consistent layer time PR 5, as WipeTowerWriter::force_feedrate_once() on the Type 1 tower): the next move
    // given a feed rate writes it even when it is the current one, so a paced stretch of the time tower starts, and the
    // move after it restarts, from an explicit F.
    WipeTowerWriter2& force_feedrate_once()
    {
        m_force_f = true;
        return *this;
    }

    const std::string&                       gcode() const { return m_gcode; }
    const std::vector<WipeTower::Extrusion>& extrusions() const { return m_extrusions; }
    float                                    x() const { return m_current_pos.x(); }
    float                                    y() const { return m_current_pos.y(); }
    const Vec2f&                             pos() const { return m_current_pos; }
    const Vec2f                              start_pos_rotated() const { return m_start_pos; }
    const Vec2f                              pos_rotated() const { return this->rotate(m_current_pos); }
    float                                    elapsed_time() const { return m_elapsed_time; }
    float                                    get_and_reset_used_filament_length()
    {
        float temp             = m_used_filament_length;
        m_used_filament_length = 0.f;
        return temp;
    }

    // Extrude with an explicitely provided amount of extrusion.
    WipeTowerWriter2& extrude_explicit(
        float x, float y, float e, float f = 0.f, bool record_length = false, bool limit_volumetric_flow = true)
    {
        if (x == m_current_pos.x() && y == m_current_pos.y() && e == 0.f && (f == 0.f || f == m_current_feedrate))
            // Neither extrusion nor a travel move.
            return *this;

        float dx  = x - m_current_pos.x();
        float dy  = y - m_current_pos.y();
        float len = std::sqrt(dx * dx + dy * dy);
        if (record_length)
            m_used_filament_length += e;

        // Now do the "internal rotation" with respect to the wipe tower center
        Vec2f rotated_current_pos(this->pos_rotated());
        Vec2f rot(this->rotate(Vec2f(x, y))); // this is where we want to go

        if (!m_preview_suppressed && e > 0.f && len > 0.f) {
            // Width of a squished extrusion, corrected for the roundings of the squished extrusions.
            // This is left zero if it is a travel move.
            float width = e * m_filpar[0].filament_area / (len * m_layer_height);
            // Correct for the roundings of a squished extrusion.
            width += m_layer_height * float(1. - M_PI / 4.);
            if (m_extrusions.empty() || m_extrusions.back().pos != rotated_current_pos)
                m_extrusions.emplace_back(WipeTower::Extrusion(rotated_current_pos, 0, m_current_tool));
            m_extrusions.emplace_back(WipeTower::Extrusion(rot, width, m_current_tool));
        }

        m_gcode += "G1";
        if (std::abs(rot.x() - rotated_current_pos.x()) > (float) EPSILON)
            m_gcode += set_format_X(rot.x());

        if (std::abs(rot.y() - rotated_current_pos.y()) > (float) EPSILON)
            m_gcode += set_format_Y(rot.y());

        if (e != 0.f)
            m_gcode += set_format_E(e);

        if (f != 0.f && (f != m_current_feedrate || m_force_f)) {
            m_force_f = false;
            if (limit_volumetric_flow) {
                float e_speed = e / (((len == 0.f) ? std::abs(e) : len) / f * 60.f);
                f /= std::max(1.f, e_speed / m_filpar[m_current_tool].max_e_speed_at(m_layer_height));
            }
            m_gcode += set_format_F(f);
        }

        // Append newline if at least one of X,Y,E,F was changed.
        // Otherwise, remove the "G1".
        if (!boost::ends_with(m_gcode, "G1"))
            m_gcode += "\n";
        else
            m_gcode.erase(m_gcode.end() - 2, m_gcode.end());

        m_current_pos.x() = x;
        m_current_pos.y() = y;

        // Update the elapsed time with a rough estimate.
        m_elapsed_time += ((len == 0.f) ? std::abs(e) : len) / m_current_feedrate * 60.f;
        return *this;
    }

    WipeTowerWriter2& extrude_explicit(
        const Vec2f& dest, float e, float f = 0.f, bool record_length = false, bool limit_volumetric_flow = true)
    {
        return extrude_explicit(dest.x(), dest.y(), e, f, record_length);
    }

    // Travel to a new XY position. f=0 means use the current value.
    WipeTowerWriter2& travel(float x, float y, float f = 0.f) { return extrude_explicit(x, y, 0.f, f); }

    WipeTowerWriter2& travel(const Vec2f& dest, float f = 0.f) { return extrude_explicit(dest.x(), dest.y(), 0.f, f); }

    // Extrude a line from current position to x, y with the extrusion amount given by m_extrusion_flow.
    WipeTowerWriter2& extrude(float x, float y, float f = 0.f)
    {
        float dx = x - m_current_pos.x();
        float dy = y - m_current_pos.y();
        return extrude_explicit(x, y, std::sqrt(dx * dx + dy * dy) * m_extrusion_flow, f, true);
    }

    WipeTowerWriter2& extrude(const Vec2f& dest, const float f = 0.f) { return extrude(dest.x(), dest.y(), f); }

    WipeTowerWriter2& rectangle(const Vec2f& ld, float width, float height, const float f = 0.f)
    {
        Vec2f corners[4];
        corners[0]           = ld;
        corners[1]           = ld + Vec2f(width, 0.f);
        corners[2]           = ld + Vec2f(width, height);
        corners[3]           = ld + Vec2f(0.f, height);
        int index_of_closest = 0;
        if (x() - ld.x() > ld.x() + width - x()) // closer to the right
            index_of_closest = 1;
        if (y() - ld.y() > ld.y() + height - y()) // closer to the top
            index_of_closest = (index_of_closest == 0 ? 3 : 2);

        travel(corners[index_of_closest].x(), y()); // travel to the closest corner
        travel(x(), corners[index_of_closest].y());

        int i = index_of_closest;
        do {
            ++i;
            if (i == 4)
                i = 0;
            extrude(corners[i], f);
        } while (i != index_of_closest);
        return (*this);
    }

    WipeTowerWriter2& rectangle(const WipeTower::box_coordinates& box, const float f = 0.f)
    {
        rectangle(Vec2f(box.ld.x(), box.ld.y()), box.ru.x() - box.lu.x(), box.ru.y() - box.rd.y(), f);
        return (*this);
    }

    WipeTowerWriter2& load(float e, float f = 0.f)
    {
        if (e == 0.f && (f == 0.f || f == m_current_feedrate))
            return *this;
        m_gcode += "G1";
        if (e != 0.f)
            m_gcode += set_format_E(e);
        if (f != 0.f && f != m_current_feedrate)
            m_gcode += set_format_F(f);
        m_gcode += "\n";
        return *this;
    }

    WipeTowerWriter2& retract(float e, float f = 0.f) { return load(-e, f); }

    // Push e mm of filament through the standing nozzle (tower interface extra prime), counted as used.
    WipeTowerWriter2& prime(float e, float f)
    {
        if (e <= 0.f)
            return *this;
        m_used_filament_length += e;
        m_elapsed_time += e / f * 60.f;
        return load(e, f);
    }

    // Loads filament while also moving towards given points in x-axis (x feedrate is limited by cutting the distance short if necessary)
    WipeTowerWriter2& load_move_x_advanced(float farthest_x, float loading_dist, float loading_speed, float max_x_speed = 50.f)
    {
        float time       = std::abs(loading_dist / loading_speed); // time that the move must take
        float x_distance = std::abs(farthest_x - x());             // max x-distance that we can travel
        float x_speed    = x_distance / time;                      // x-speed to do it in that time

        if (x_speed > max_x_speed) {
            // Necessary x_speed is too high - we must shorten the distance to achieve max_x_speed and still respect the time.
            x_distance = max_x_speed * time;
            x_speed    = max_x_speed;
        }

        float end_point = x() + (farthest_x > x() ? 1.f : -1.f) * x_distance;
        return extrude_explicit(end_point, y(), loading_dist, x_speed * 60.f, false, false);
    }

    // Loads filament while also moving towards given point in x-axis. Unlike the previous function, this one respects
    // both the loading_speed and x_speed. Can shorten the move.
    WipeTowerWriter2& load_move_x_advanced_there_and_back(float farthest_x, float e_dist, float e_speed, float x_speed)
    {
        float old_x      = x();
        float time       = std::abs(e_dist / e_speed);           // time that the whole move must take
        float x_max_dist = std::abs(farthest_x - x());           // max x-distance that we can travel
        float x_dist     = x_speed * time;                       // totel x-distance to travel during the move
        int   n          = int(x_dist / (2 * x_max_dist) + 1.f); // how many there and back moves should we do
        float r          = 2 * n * x_max_dist / x_dist;          // actual/required dist if the move is not shortened

        float end_point = x() + (farthest_x > x() ? 1.f : -1.f) * x_max_dist / r;
        for (int i = 0; i < n; ++i) {
            extrude_explicit(end_point, y(), e_dist / (2.f * n), x_speed * 60.f, false, false);
            extrude_explicit(old_x, y(), e_dist / (2.f * n), x_speed * 60.f, false, false);
        }
        return *this;
    }

    // Elevate the extruder head above the current print_z position.
    WipeTowerWriter2& z_hop(float hop, float f = 0.f)
    {
        m_gcode += std::string("G1") + set_format_Z(m_current_z + hop);
        if (f != 0 && f != m_current_feedrate)
            m_gcode += set_format_F(f);
        m_gcode += "\n";
        return *this;
    }

    // Lower the extruder head back to the current print_z position.
    WipeTowerWriter2& z_hop_reset(float f = 0.f) { return z_hop(0, f); }

    // Move to x1, +y_increment,
    // extrude quickly amount e to x2 with feed f.
    WipeTowerWriter2& ram(float x1, float x2, float dy, float e0, float e, float f)
    {
        extrude_explicit(x1, m_current_pos.y() + dy, e0, f, true, false);
        extrude_explicit(x2, m_current_pos.y(), e, 0.f, true, false);
        return *this;
    }

    // Let the end of the pulled out filament cool down in the cooling tube
    // by moving up and down and moving the print head left / right
    // at the current Y position to spread the leaking material.
    WipeTowerWriter2& cool(float x1, float x2, float e1, float e2, float f)
    {
        extrude_explicit(x1, m_current_pos.y(), e1, f, false, false);
        extrude_explicit(x2, m_current_pos.y(), e2, false, false);
        return *this;
    }

    WipeTowerWriter2& set_tool(size_t tool)
    {
        m_current_tool = tool;
        return *this;
    }

    // Set extruder temperature, don't wait by default.
    WipeTowerWriter2& set_extruder_temp(int temperature, bool wait = false)
    {
        // Sync the temperature change with motion. Edge has no comment/sync args on this helper
        // (Orca #17246 added those for unsynced interface cooldowns); interface_after_wipe already
        // writes GCodeWriter::set_temperature without a planner flush.
        m_gcode += flush_planner_queue_command(m_gcode_flavor);
        m_gcode += "M" + std::to_string(wait ? 109 : 104) + " S" + std::to_string(temperature) + "\n";
        return *this;
    }

    // Wait for a period of time (seconds).
    WipeTowerWriter2& wait(float time)
    {
        if (time == 0.f)
            return *this;
        m_gcode += wait_command(m_gcode_flavor, time);
        return *this;
    }

    // Whether the firmware can back up and restore the speed override (M220 B / M220 R).
    // This is only supported by Prusa at this point (https://github.com/prusa3d/PrusaSlicer/issues/3114)
    // u1 特殊处理
    bool has_speed_override_backup() const
    {
        return m_gcode_flavor == gcfMarlinLegacy || m_gcode_flavor == gcfMarlinFirmware || is_snapmaker_u1();
    }

    // Set speed factor override percentage. Not where it can't be restored: it would undo the speed set on the printer.
    WipeTowerWriter2& speed_override(int speed)
    {
        if (has_speed_override_backup())
            m_gcode += "M220 S" + std::to_string(speed) + "\n";
        return *this;
    }

    // Let the firmware back up the active speed override value.
    WipeTowerWriter2& speed_override_backup()
    {
        if (has_speed_override_backup())
            m_gcode += "M220 B\n";
        return *this;
    }

    // Let the firmware restore the active speed override value.
    WipeTowerWriter2& speed_override_restore()
    {
        if (has_speed_override_backup())
            m_gcode += "M220 R\n";
        return *this;
    }

    // Set digital trimpot motor
    WipeTowerWriter2& set_extruder_trimpot(int current)
    {
        if (m_gcode_flavor == gcfKlipper)
            return *this;
        if (m_gcode_flavor == gcfRepRapSprinter || m_gcode_flavor == gcfRepRapFirmware)
            m_gcode += "M906 E";
        else
            m_gcode += "M907 E";
        m_gcode += std::to_string(current) + "\n";
        return *this;
    }

    WipeTowerWriter2& flush_planner_queue()
    {
        // Toolchange boundaries: on Klipper M400 here only stalls the toolhead over the tower.
        if (m_gcode_flavor != gcfKlipper)
            m_gcode += flush_planner_queue_command(m_gcode_flavor);
        return *this;
    }

    // Reset internal extruder counter.
    WipeTowerWriter2& reset_extruder()
    {
        m_gcode += "G92 E0\n";
        return *this;
    }

    WipeTowerWriter2& comment_with_value(const char* comment, int value)
    {
        m_gcode += std::string(";") + comment + std::to_string(value) + "\n";
        return *this;
    }

    WipeTowerWriter2& set_fan(unsigned speed)
    {
        if (speed == m_last_fan_speed)
            return *this;
        if (speed == 0)
            m_gcode += "M107\n";
        else
            m_gcode += "M106 S" + std::to_string(unsigned(255.0 * speed / 100.0)) + "\n";
        m_last_fan_speed = speed;
        return *this;
    }

    WipeTowerWriter2& append(const std::string& text)
    {
        m_gcode += text;
        return *this;
    }

    const std::vector<Vec2f>& wipe_path() const { return m_wipe_path; }

    WipeTowerWriter2& add_wipe_point(const Vec2f& pt)
    {
        m_wipe_path.push_back(rotate(pt));
        return *this;
    }

    WipeTowerWriter2& add_wipe_point(float x, float y) { return add_wipe_point(Vec2f(x, y)); }

    // Extrude with an explicitely provided amount of extrusion.
    WipeTowerWriter2& extrude_arc_explicit(ArcSegment& arc,
                                           float       f             = 0.f,
                                           bool        record_length = false,
                                           LimitFlow   limit_flow    = LimitFlow::LimitPrintFlow)
    {
        float x   = (float) unscale(arc.end_point).x();
        float y   = (float) unscale(arc.end_point).y();
        float len = unscaled<float>(arc.length);
        float e   = len * m_extrusion_flow;
        if (len < (float) EPSILON && e == 0.f && (f == 0.f || f == m_current_feedrate))
            // Neither extrusion nor a travel move.
            return *this;
        if (record_length)
            m_used_filament_length += e;

        // Now do the "internal rotation" with respect to the wipe tower center
        Vec2f rotated_current_pos(this->pos_rotated());
        Vec2f rot(this->rotate(Vec2f(x, y))); // this is where we want to go

        if (!m_preview_suppressed && e > 0.f && len > 0.f) {
#if ENABLE_GCODE_VIEWER_DATA_CHECKING
            change_analyzer_mm3_per_mm(len, e);
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING
       // Width of a squished extrusion, corrected for the roundings of the squished extrusions.
       // This is left zero if it is a travel move.
            float width = e * m_filpar[0].filament_area / (len * m_layer_height);
            // Correct for the roundings of a squished extrusion.
            width += m_layer_height * float(1. - M_PI / 4.);
            if (m_extrusions.empty() || m_extrusions.back().pos != rotated_current_pos)
                m_extrusions.emplace_back(WipeTower::Extrusion(rotated_current_pos, 0, m_current_tool));
            {
                int n = arc_fit_size;
                for (int j = 0; j < n; j++) {
                    float cur_angle = arc.polar_start_theta + (float) j / n * arc.angle_radians;
                    if (cur_angle > 2 * PI)
                        cur_angle -= 2 * PI;
                    else if (cur_angle < 0)
                        cur_angle += 2 * PI;
                    Point tmp = arc.center + Point{arc.radius * std::cos(cur_angle), arc.radius * std::sin(cur_angle)};
                    m_extrusions.emplace_back(WipeTower::Extrusion(this->rotate(unscaled<float>(tmp)), width, m_current_tool));
                }
                m_extrusions.emplace_back(WipeTower::Extrusion(rot, width, m_current_tool));
            }
        }

        // if (e == 0.f) {
        //     m_gcode += set_travel_acceleration();
        // } else {
        //     m_gcode += set_normal_acceleration();
        // }

        m_gcode += arc.direction == ArcDirection::Arc_Dir_CCW ? "G3" : "G2";
        const Vec2f center_offset = this->rotate(unscaled<float>(arc.center)) - rotated_current_pos;
        m_gcode += set_format_X(rot.x());
        m_gcode += set_format_Y(rot.y());
        m_gcode += set_format_I(center_offset.x());
        m_gcode += set_format_J(center_offset.y());

        if (e != 0.f)
            m_gcode += set_format_E(e);

        if (f != 0.f && (f != m_current_feedrate || m_force_f)) {
            m_force_f = false;
            if (limit_flow != LimitFlow::None) {
                float e_speed = e / (((len == 0.f) ? std::abs(e) : len) / f * 60.f);
                float tmp     = m_filpar[m_current_tool].max_e_speed_at(m_layer_height);
                // if (limit_flow == LimitFlow::LimitRammingFlow)
                //     tmp = m_filpar[m_current_tool].max_e_ramming_speed;
                f /= std::max(1.f, e_speed / tmp);
            }
            m_gcode += set_format_F(f);
        }

        m_current_pos.x() = x;
        m_current_pos.y() = y;

        // Update the elapsed time with a rough estimate.
        m_elapsed_time += ((len == 0.f) ? std::abs(e) : len) / m_current_feedrate * 60.f;
        m_gcode += "\n";
        return *this;
    }

    WipeTowerWriter2& extrude_arc(ArcSegment& arc, float f = 0.f, LimitFlow limit_flow = LimitFlow::LimitPrintFlow)
    {
        return extrude_arc_explicit(arc, f, false, limit_flow);
    }

    void generate_path(Polylines& pls, float feedrate, float retract_length, float retract_speed, bool used_fillet)
    {
        auto get_closet_idx = [this](std::vector<Segment>& corners) -> int {
            Vec2f anchor{this->m_current_pos.x(), this->m_current_pos.y()};
            int   closestIndex = -1;
            float minDistance  = std::numeric_limits<float>::max();
            for (int i = 0; i < corners.size(); ++i) {
                float distance = (corners[i].start - anchor).squaredNorm();
                if (distance < minDistance) {
                    minDistance  = distance;
                    closestIndex = i;
                }
            }
            return closestIndex;
        };
        std::vector<Segment> segments;
        if (m_enable_arc_fitting) {
            for (auto& pl : pls)
                pl.simplify_by_fitting_arc(SCALED_WIPE_TOWER_RESOLUTION);

            for (const auto& pl : pls) {
                if (pl.points.size() < 2)
                    continue;
                for (int i = 0; i < pl.fitting_result.size(); i++) {
                    if (pl.fitting_result[i].path_type == EMovePathType::Linear_move) {
                        for (int j = pl.fitting_result[i].start_point_index; j < pl.fitting_result[i].end_point_index; j++)
                            segments.push_back({unscaled<float>(pl.points[j]), unscaled<float>(pl.points[j + 1])});
                    } else {
                        int beg = pl.fitting_result[i].start_point_index;
                        int end = pl.fitting_result[i].end_point_index;
                        segments.push_back({unscaled<float>(pl.points[beg]), unscaled<float>(pl.points[end])});
                        segments.back().is_arc     = true;
                        segments.back().arcsegment = pl.fitting_result[i].arc_data;
                    }
                }
            }
            for (auto& pl : pls)
                pl.simplify(SCALED_WIPE_TOWER_RESOLUTION);

        } else {
            for (const auto& pl : pls) {
                if (pl.points.size() < 2)
                    continue;
                for (int i = 0; i < pl.size() - 1; i++) {
                    segments.push_back({unscaled<float>(pl.points[i]), unscaled<float>(pl.points[i + 1])});
                }
            }
        }

        int index_of_closest = get_closet_idx(segments);
        int i                = index_of_closest;
        travel(segments[i].start); // travel to the closest points
        segments[i].is_arc ? extrude_arc(segments[i].arcsegment, feedrate) : extrude(segments[i].end, feedrate);
        do {
            i = (i + 1) % segments.size();
            if (i == index_of_closest)
                break;
            float dx  = segments[i].start.x() - m_current_pos.x();
            float dy  = segments[i].start.y() - m_current_pos.y();
            float len = std::sqrt(dx * dx + dy * dy);
            if (len > EPSILON) {
                retract(retract_length, retract_speed);
                travel(segments[i].start, 600.);
                retract(-retract_length, retract_speed);
            }
            segments[i].is_arc ? extrude_arc(segments[i].arcsegment, feedrate) : extrude(segments[i].end, feedrate);
        } while (1);
    }

    void spiral_flat_ironing(const Vec2f& center, float area, float step_length, float feedrate)
    {
        if (step_length <= 0.f) {
            return;
        }
        float edge_length = std::sqrt(area);
        Vec2f box_max = center + Vec2f{step_length, step_length};
        Vec2f box_min = center - Vec2f{step_length, step_length};
        int n = std::ceil(edge_length / step_length / 2.f);
        if (n <= 0) {
            return;
        }
        while (n--) {
            travel(box_max.x(), m_current_pos.y(), feedrate);
            travel(m_current_pos.x(), box_max.y(), feedrate);
            travel(box_min.x(), m_current_pos.y(), feedrate);
            travel(m_current_pos.x(), box_min.y(), feedrate);

            box_max += Vec2f{step_length, step_length};
            box_min -= Vec2f{step_length, step_length};
        }
    }

    void set_is_prime(bool is_prime) { m_is_prime = is_prime; }
    bool get_is_prime() const { return m_is_prime; }
private:
    Vec2f                                              m_start_pos;
    Vec2f                                              m_current_pos;
    std::vector<Vec2f>                                 m_wipe_path;
    float                                              m_current_z;
    float                                              m_current_feedrate;
    bool                                               m_force_f = false;
    size_t                                             m_current_tool;
    float                                              m_layer_height;
    float                                              m_extrusion_flow;
    bool                                               m_preview_suppressed;
    std::string                                        m_gcode;
    std::vector<WipeTower::Extrusion>                  m_extrusions;
    float                                              m_elapsed_time;
    float                                              m_internal_angle       = 0.f;
    float                                              m_y_shift              = 0.f;
    float                                              m_wipe_tower_width     = 0.f;
    float                                              m_wipe_tower_depth     = 0.f;
    unsigned                                           m_last_fan_speed       = 0;
    int                                                current_temp           = -1;
    float                                              m_used_filament_length = 0.f;
    GCodeFlavor                                        m_gcode_flavor;
    bool                                               m_enable_arc_fitting = false;
    const std::vector<WipeTower2::FilamentParameters>& m_filpar;
    std::string                                        m_printer_model;
    bool m_is_prime = false;

    // 判断是否是 Snapmaker U1 打印机
    bool is_snapmaker_u1() const { return boost::icontains(m_printer_model, "Snapmaker") && boost::icontains(m_printer_model, "U1"); }

    std::string set_format_X(float x)
    {
        m_current_pos.x() = x;
        return " X" + Slic3r::float_to_string_decimal_point(x, 3);
    }

    std::string set_format_Y(float y)
    {
        m_current_pos.y() = y;
        return " Y" + Slic3r::float_to_string_decimal_point(y, 3);
    }

    std::string set_format_Z(float z) { return " Z" + Slic3r::float_to_string_decimal_point(z, 3); }

    std::string set_format_E(float e) { return " E" + Slic3r::float_to_string_decimal_point(e, 4); }

    std::string set_format_F(float f)
    {
        char buf[64];
        sprintf(buf, " F%d", int(floor(f + 0.5f)));
        m_current_feedrate = f;
        return buf;
    }
    std::string set_format_I(float i) { return " I" + Slic3r::float_to_string_decimal_point(i, 3); }
    std::string set_format_J(float j) { return " J" + Slic3r::float_to_string_decimal_point(j, 3); }

    WipeTowerWriter2& operator=(const WipeTowerWriter2& rhs);

public:
    // Rotate the point around center of the wipe tower about given angle (in degrees)
    Vec2f rotate(Vec2f pt) const
    {
        pt.x() -= m_wipe_tower_width / 2.f;
        pt.y() += m_y_shift - m_wipe_tower_depth / 2.f;
        double angle = m_internal_angle * float(M_PI / 180.);
        double c     = cos(angle);
        double s     = sin(angle);
        Vec2f  result(float(pt.x() * c - pt.y() * s) + m_wipe_tower_width / 2.f, float(pt.x() * s + pt.y() * c) + m_wipe_tower_depth / 2.f);

        // Orca #15035: the rib offset shifts the whole output after the internal rotation (zero unless rib).
        return result + m_origin_offset;
    }

    // Orca #15035: shift every point the writer emits (G-code, extrusions, wipe path, start position).
    // Set before set_initial_position(), like WipeTowerWriter::set_origin_offset() on the Type1 tower.
    WipeTowerWriter2& set_origin_offset(const Vec2f& offset)
    {
        m_origin_offset = offset;
        return *this;
    }

private:
    Vec2f m_origin_offset = Vec2f::Zero();

}; // class WipeTowerWriter2

WipeTower::ToolChangeResult WipeTower2::construct_tcr(WipeTowerWriter2& writer, bool priming, size_t old_tool, bool is_finish) const
{
    WipeTower::ToolChangeResult result;
    result.priming         = priming;
    result.initial_tool    = int(old_tool);
    result.new_tool        = int(m_current_tool);
    result.print_z         = m_z_pos;
    result.layer_height    = m_layer_height;
    result.elapsed_time    = writer.elapsed_time();
    result.start_pos       = writer.start_pos_rotated();
    result.end_pos         = priming ? writer.pos() : writer.pos_rotated();
    result.gcode           = std::move(writer.gcode());
    result.extrusions      = std::move(writer.extrusions());
    result.wipe_path       = std::move(writer.wipe_path());
    result.is_finish_first = is_finish;
    return result;
}

bool WipeTower2::wait_for_temp_enabled(const PrintConfig& config)
{
    // SEMM runs its own unload/load temperature sequence; the GUI hides the option
    // there but a profile may still carry it set.
    return config.wait_for_temp_on_wipe_tower.value && !config.single_extruder_multi_material.value;
}

bool WipeTower2::use_gap_wall(const PrintConfig& config)
{
    return config.wipe_tower_wall_gap.value;
}

WipeTower2::WipeTower2(const PrintConfig&                     config,
                       const PrintRegionConfig&               default_region_config,
                       int                                    plate_idx,
                       Vec3d                                  plate_origin,
                       const std::vector<std::vector<float>>& wiping_matrix,
                       size_t                                 initial_tool)
    : WipeTower2(config, default_region_config, Vec2d(config.wipe_tower_x.get_at(plate_idx), config.wipe_tower_y.get_at(plate_idx)),
                 plate_origin, wiping_matrix, initial_tool)
{}

void WipeTower2::set_object_tower(const PrintConfig &config)
{
    m_sparse_layers_skipped  = wipe_tower_sparse_layers_skipped(config, true);
    m_sparse_layers_combined = wipe_tower_sparse_layers_combined(config, true);
}

WipeTower2::WipeTower2(const PrintConfig&                     config,
                       const PrintRegionConfig&               default_region_config,
                       const Vec2d                           &wipe_tower_pos,
                       Vec3d                                  plate_origin,
                       const std::vector<std::vector<float>>& wiping_matrix,
                       size_t                                 initial_tool)
    : m_semm(config.single_extruder_multi_material.value)
    , m_enable_filament_ramming(config.enable_filament_ramming.value)
    , m_wipe_tower_pos(wipe_tower_pos.x(), wipe_tower_pos.y())
    , m_wipe_tower_width(float(config.prime_tower_width))
    , m_wipe_tower_rotation_angle(float(config.wipe_tower_rotation_angle))
    , m_wipe_tower_brim_width(float(config.prime_tower_brim_width))
    , m_prime_tower_brim_chamfer(config.prime_tower_brim_chamfer)
    , m_prime_tower_brim_chamfer_max_width(float(config.prime_tower_brim_chamfer_max_width))
    , m_wipe_tower_cone_angle(float(config.wipe_tower_cone_angle))
    , m_extra_flow(float(config.wipe_tower_extra_flow / 100.))
    , m_extra_spacing_wipe(float(config.wipe_tower_extra_spacing / 100. * config.wipe_tower_extra_flow / 100.))
    , m_extra_spacing_ramming(float(config.wipe_tower_extra_spacing / 100.))
    , m_local_z_wipe_tower_purge_lines(float(config.local_z_wipe_tower_purge_lines))
    , m_y_shift(0.f)
    , m_z_pos(0.f)
    , m_bridging(float(config.wipe_tower_bridging))
    , m_sparse_layers_skipped(wipe_tower_sparse_layers_skipped(config))
    , m_sparse_layers_combined(wipe_tower_sparse_layers_combined(config))
    , m_gcode_flavor(config.gcode_flavor)
    , m_use_firmware_retraction(config.use_firmware_retraction.value)
    , m_travel_speed(float(get_value_at(config, config.travel_speed, ConfigFlowDomain::Process, initial_tool)))
    , m_infill_speed(float(get_value_at(config, default_region_config.sparse_infill_speed, ConfigFlowDomain::Process, initial_tool)))
    , m_perimeter_speed(float(get_value_at(config, default_region_config.inner_wall_speed, ConfigFlowDomain::Process, initial_tool)))
    , m_current_tool(initial_tool)
    , wipe_volumes(wiping_matrix)
    , m_wipe_tower_max_purge_speed(float(config.wipe_tower_max_purge_speed))
    , m_change_pressure(config.enable_change_pressure_when_wiping)
    , m_change_pressure_value(config.ramming_pressure_advance_value)
    , m_ramming_width_ratio(config.ramming_line_width_ratio)
    , m_enable_arc_fitting(config.enable_arc_fitting)
    , m_used_fillet(config.wipe_tower_fillet_wall)
    , m_use_gap_wall(use_gap_wall(config))
    , m_stagger_toolchange_start(config.wipe_tower_stagger_toolchange_start.value)
    , m_rib_width(config.wipe_tower_rib_width)
    , m_extra_rib_length(config.wipe_tower_extra_rib_length)
    , m_wall_type((int) config.wipe_tower_wall_type)
{
    // Read absolute value of first layer speed, if given as percentage,
    // it is taken over following default. Speeds from config are not
    // easily accessible here.
    const float default_speed = 60.f;
    m_first_layer_speed = float(get_value_at(config, config.initial_layer_speed, ConfigFlowDomain::Process, initial_tool));
    if (m_first_layer_speed == 0.f) // just to make sure autospeed doesn't break it.
        m_first_layer_speed = default_speed / 2.f;

    // Edge (tower cool phase 3): the first layer's travel speed (as GCodeWriter::travel_speed()), and what the computed
    // dwell of the tower pre-cool reads from the process and printer.
    {
        const auto ilt             = get_value_at(config, config.initial_layer_travel_speed, ConfigFlowDomain::Process, initial_tool);
        m_first_layer_travel_speed = float(ilt.percent ? ilt.value * 0.01 * m_travel_speed : ilt.value);
        if (m_first_layer_travel_speed <= 0.f)
            m_first_layer_travel_speed = m_travel_speed;
    }
    m_standby_temperature_delta = config.standby_temperature_delta.value;
    m_precool_max_time          = std::max(0.f, float(config.tower_precool_max_time.value));

    // Autospeed may be used...
    if (m_infill_speed == 0.f)
        m_infill_speed = 80.f;
    if (m_perimeter_speed == 0.f)
        m_perimeter_speed = 80.f;

    // If this is a single extruder MM printer, we will use all the SE-specific config values.
    // Otherwise, the defaults will be used to turn off the SE stuff.
    if (m_semm) {
        m_cooling_tube_retraction = float(config.cooling_tube_retraction);
        m_cooling_tube_length     = float(config.cooling_tube_length);
        m_parking_pos_retraction  = float(config.parking_pos_retraction);
        m_extra_loading_move      = float(config.extra_loading_move);
        m_set_extruder_trimpot    = config.high_current_on_filament_swap;
    }

    m_is_mk4mmu3 = boost::icontains(config.printer_notes.value, "PRINTER_MODEL_MK4") && boost::icontains(config.printer_notes.value, "MMU");

    // 保存打印机型号信息
    m_printer_model = config.printer_model.value;

    // Calculate where the priming lines should be - very naive test not detecting parallelograms etc.
    const std::vector<Vec2d>& bed_points = config.printable_area.values;
    BoundingBoxf              bb(bed_points);
    m_bed_width = float(bb.size().x());
    m_bed_shape = (bed_points.size() == 4 ? RectangularBed : CircularBed);

    if (m_bed_shape == CircularBed) {
        // this may still be a custom bed, check that the points are roughly on a circle
        double r2     = std::pow(m_bed_width / 2., 2.);
        double lim2   = std::pow(m_bed_width / 10., 2.);
        Vec2d  center = bb.center();
        for (const Vec2d& pt : bed_points)
            if (std::abs(std::pow(pt.x() - center.x(), 2.) + std::pow(pt.y() - center.y(), 2.) - r2) > lim2) {
                m_bed_shape = CustomBed;
                break;
            }
    }

    m_bed_bottom_left = m_bed_shape == RectangularBed ? Vec2f(bed_points.front().x(), bed_points.front().y()) : Vec2f::Zero();

    m_interface  = TowerInterface::Settings::from_config(config, true);
    m_shared_bed = TowerInterface::shared_printable_box(config);

    // Orca #15144.
    m_wait_for_temp_on_wipe_tower = wait_for_temp_enabled(config);
    m_bed_polygon                 = Polygon::new_scale(bed_points);

    // Edge: Type 2 material-category bands.
    m_material_blocks = config.wipe_tower_material_blocks.value;
}

void reseat_wipe_tower2_iterators(WipeTower2 &dst, const WipeTower2 &src)
{
    if (dst.m_plan.empty() || src.m_plan.empty() || src.m_layer_info == src.m_plan.end()) {
        dst.m_layer_info         = dst.m_plan.end();
        dst.m_active_tool_change = nullptr;
        return;
    }
    const ptrdiff_t idx = src.m_layer_info - src.m_plan.begin();
    if (idx < 0 || static_cast<size_t>(idx) >= dst.m_plan.size()) {
        dst.m_layer_info         = dst.m_plan.end();
        dst.m_active_tool_change = nullptr;
        return;
    }
    dst.m_layer_info         = dst.m_plan.begin() + idx;
    dst.m_active_tool_change = nullptr;
    if (src.m_active_tool_change == nullptr)
        return;
    auto remap = [&](const std::vector<WipeTower2::WipeTowerInfo::ToolChange> &from,
                     std::vector<WipeTower2::WipeTowerInfo::ToolChange>       &to) {
        for (size_t i = 0; i < from.size() && i < to.size(); ++i)
            if (&from[i] == src.m_active_tool_change) {
                dst.m_active_tool_change = &to[i];
                return true;
            }
        return false;
    };
    if (!remap(src.m_layer_info->tool_changes, dst.m_layer_info->tool_changes))
        remap(src.m_layer_info->local_z_tool_changes, dst.m_layer_info->local_z_tool_changes);
}

void WipeTower2::copy_assign_from(const WipeTower2 &o)
{
    m_change_pressure                    = o.m_change_pressure;
    m_change_pressure_value              = o.m_change_pressure_value;
    m_ramming_width_ratio                = o.m_ramming_width_ratio;
    m_semm                               = o.m_semm;
    m_enable_filament_ramming            = o.m_enable_filament_ramming;
    m_is_mk4mmu3                         = o.m_is_mk4mmu3;
    m_printer_model                      = o.m_printer_model;
    m_wipe_tower_pos                     = o.m_wipe_tower_pos;
    m_wipe_tower_width                   = o.m_wipe_tower_width;
    m_wipe_tower_depth                   = o.m_wipe_tower_depth;
    m_wipe_tower_height                  = o.m_wipe_tower_height;
    m_wipe_tower_cone_angle              = o.m_wipe_tower_cone_angle;
    m_wipe_tower_brim_width              = o.m_wipe_tower_brim_width;
    m_wipe_tower_brim_width_real         = o.m_wipe_tower_brim_width_real;
    m_prime_tower_brim_chamfer           = o.m_prime_tower_brim_chamfer;
    m_prime_tower_brim_chamfer_max_width = o.m_prime_tower_brim_chamfer_max_width;
    m_wipe_tower_rotation_angle          = o.m_wipe_tower_rotation_angle;
    m_internal_rotation                  = o.m_internal_rotation;
    m_y_shift                            = o.m_y_shift;
    m_z_pos                              = o.m_z_pos;
    m_layer_height                       = o.m_layer_height;
    m_max_color_changes                  = o.m_max_color_changes;
    m_old_temperature                    = o.m_old_temperature;
    m_travel_speed                       = o.m_travel_speed;
    m_infill_speed                       = o.m_infill_speed;
    m_wipe_tower_max_purge_speed         = o.m_wipe_tower_max_purge_speed;
    m_perimeter_speed                    = o.m_perimeter_speed;
    m_first_layer_speed                  = o.m_first_layer_speed;
    m_first_layer_travel_speed           = o.m_first_layer_travel_speed;
    m_standby_temperature_delta          = o.m_standby_temperature_delta;
    m_precool_max_time                   = o.m_precool_max_time;
    m_first_layer_idx                    = o.m_first_layer_idx;
    m_wall_type                          = o.m_wall_type;
    m_used_fillet                        = o.m_used_fillet;
    m_use_gap_wall                       = o.m_use_gap_wall;
    m_rib_width                          = o.m_rib_width;
    m_extra_rib_length                   = o.m_extra_rib_length;
    m_wall_skip_points                   = o.m_wall_skip_points;
    m_interface_gap_points               = o.m_interface_gap_points;
    m_interface                          = o.m_interface;
    m_shared_bed                         = o.m_shared_bed;
    m_wait_for_temp_on_wipe_tower        = o.m_wait_for_temp_on_wipe_tower;
    m_bed_polygon                        = o.m_bed_polygon;
    m_run_in_reserve                     = o.m_run_in_reserve;
    m_rib_length                         = o.m_rib_length;
    m_rib_offset                         = o.m_rib_offset;
    m_rib_footprint                      = o.m_rib_footprint;
    m_first_layer_wall                   = o.m_first_layer_wall;
    m_whole_row_wipe                     = o.m_whole_row_wipe;
    m_precool_visit                      = o.m_precool_visit;
    m_wipe_tower_filament_forced         = o.m_wipe_tower_filament_forced;
    m_enable_arc_fitting                 = o.m_enable_arc_fitting;
    m_outer_wall                         = o.m_outer_wall;
    m_printed_wall                       = o.m_printed_wall;
    m_bed_outline                        = o.m_bed_outline;
    m_time_tower                         = o.m_time_tower;
    m_time_tower_loops                   = o.m_time_tower_loops;
    m_time_tower_conditioning            = o.m_time_tower_conditioning;
    m_cooling_tube_retraction            = o.m_cooling_tube_retraction;
    m_cooling_tube_length                = o.m_cooling_tube_length;
    m_parking_pos_retraction             = o.m_parking_pos_retraction;
    m_extra_loading_move                 = o.m_extra_loading_move;
    m_bridging                           = o.m_bridging;
    m_sparse_layers_skipped              = o.m_sparse_layers_skipped;
    m_sparse_layers_combined             = o.m_sparse_layers_combined;
    m_set_extruder_trimpot               = o.m_set_extruder_trimpot;
    m_adhesion                           = o.m_adhesion;
    m_gcode_flavor                       = o.m_gcode_flavor;
    m_use_firmware_retraction            = o.m_use_firmware_retraction;
    m_bed_shape                          = o.m_bed_shape;
    m_bed_width                          = o.m_bed_width;
    m_bed_bottom_left                    = o.m_bed_bottom_left;
    m_perimeter_width                    = o.m_perimeter_width;
    m_extrusion_flow                     = o.m_extrusion_flow;
    m_filpar                             = o.m_filpar;
    m_num_layer_changes                  = o.m_num_layer_changes;
    m_num_tool_changes                   = o.m_num_tool_changes;
    m_current_shape                      = o.m_current_shape;
    m_current_tool                       = o.m_current_tool;
    m_depth_traversed                    = o.m_depth_traversed;
    m_current_layer_finished             = o.m_current_layer_finished;
    m_final_purge_on_tower               = o.m_final_purge_on_tower;
    m_suppress_ramming                   = o.m_suppress_ramming;
    m_stagger_toolchange_start           = o.m_stagger_toolchange_start;
    m_left_to_right                      = o.m_left_to_right;
    m_extra_flow                         = o.m_extra_flow;
    m_extra_spacing_wipe                 = o.m_extra_spacing_wipe;
    m_extra_spacing_ramming              = o.m_extra_spacing_ramming;
    m_local_z_wipe_tower_purge_lines     = o.m_local_z_wipe_tower_purge_lines;
    m_plan                               = o.m_plan;
    m_current_height                     = o.m_current_height;
    m_used_filament_length               = o.m_used_filament_length;
    m_used_filament_length_until_layer   = o.m_used_filament_length_until_layer;
    m_material_blocks                    = o.m_material_blocks;
    m_blocks_active                      = o.m_blocks_active;
    m_block_shrink                       = o.m_block_shrink;
    m_block_categories                   = o.m_block_categories;
    m_block_start                        = o.m_block_start;
    m_block_depth                        = o.m_block_depth;
    m_block_total                        = o.m_block_total;
    m_block_last_layer                   = o.m_block_last_layer;
    m_block_local_start                  = o.m_block_local_start;
    m_block_used                         = o.m_block_used;
    m_block_layer_turned                 = o.m_block_layer_turned;
    m_block_last_use                     = o.m_block_last_use;
    m_block_layer_depth                  = o.m_block_layer_depth;
    m_block_layer_shift                  = o.m_block_layer_shift;
    m_block_rib_floor                    = o.m_block_rib_floor;
    m_slow_first_wipe_row                = o.m_slow_first_wipe_row;
    m_block_final_band                   = o.m_block_final_band;
    m_block_one_wall                     = o.m_block_one_wall;
    m_block_wall_tool                    = o.m_block_wall_tool;
    m_block_shell_idx                    = o.m_block_shell_idx;
    m_block_shell_tool                   = o.m_block_shell_tool;
    reseat_wipe_tower2_iterators(*this, o);
}

WipeTower2::WipeTower2(const WipeTower2 &other) : wipe_volumes(other.wipe_volumes) { copy_assign_from(other); }

WipeTower2 &WipeTower2::operator=(const WipeTower2 &other)
{
    if (this == &other)
        return *this;
    // wipe_volumes is const and was set at construction; the two towers share the same matrix.
    copy_assign_from(other);
    return *this;
}

void WipeTower2::set_extruder(size_t idx, const PrintConfig& config)
{
    // while (m_filpar.size() < idx+1)   // makes sure the required element is in the vector
    m_filpar.push_back(FilamentParameters());

    m_filpar[idx].material = config.filament_type.get_at(idx);
    m_filpar[idx].is_soluble = config.wipe_tower_filament == 0 ? config.filament_soluble.get_at(idx) :
                               (idx != size_t(config.wipe_tower_filament - 1));
    // Orca #15035: support filaments bond poorly to what is printed on them, so like soluble ones they
    // do not print the tower's shell when another filament is on the layer. A forced wipe tower
    // filament (folded into is_soluble above) decides on its own.
    m_wipe_tower_filament_forced = config.wipe_tower_filament > 0;
    m_filpar[idx].is_support     = !m_wipe_tower_filament_forced && config.filament_is_support.get_at(idx);
    const unsigned int filament_id = (unsigned int) idx;
    m_filpar[idx].temperature = get_value_at(config, config.nozzle_temperature, ConfigFlowDomain::Filament, filament_id);
    m_filpar[idx].first_layer_temperature =
        get_value_at(config, config.nozzle_temperature_initial_layer, ConfigFlowDomain::Filament, filament_id);
    // 0 means "keep the first layer's". Written as it is, it would turn the heater off.
    if (m_filpar[idx].temperature == 0)
        m_filpar[idx].temperature = m_filpar[idx].first_layer_temperature;
    m_filpar[idx].filament_minimal_purge_on_wipe_tower =
        get_value_at(config, config.filament_minimal_purge_on_wipe_tower, ConfigFlowDomain::Filament, filament_id);
    m_filpar[idx].flat_iron_area                       = config.filament_tower_ironing_area.get_at(idx);
    m_filpar[idx].pressure_advance_enabled =
        get_value_at(config, config.enable_pressure_advance, ConfigFlowDomain::Filament, filament_id);
    m_filpar[idx].pressure_advance = float(get_value_at(config, config.pressure_advance, ConfigFlowDomain::Filament, filament_id));
    m_filpar[idx].pressure_advance_reset = m_filpar[idx].pressure_advance_enabled ||
                                           gcode_sets_pressure_advance(config.filament_start_gcode.get_at(idx)) ||
                                           gcode_sets_pressure_advance(config.change_filament_gcode.value);

    // If this is a single extruder MM printer, we will use all the SE-specific config values.
    // Otherwise, the defaults will be used to turn off the SE stuff.
    if (m_semm) {
        m_filpar[idx].loading_speed                   = float(config.filament_loading_speed.get_at(idx));
        m_filpar[idx].loading_speed_start             = float(config.filament_loading_speed_start.get_at(idx));
        m_filpar[idx].unloading_speed                 = float(config.filament_unloading_speed.get_at(idx));
        m_filpar[idx].unloading_speed_start           = float(config.filament_unloading_speed_start.get_at(idx));
        m_filpar[idx].delay                           = float(config.filament_toolchange_delay.get_at(idx));
        m_filpar[idx].cooling_moves                   = config.filament_cooling_moves.get_at(idx);
        m_filpar[idx].cooling_initial_speed           = float(config.filament_cooling_initial_speed.get_at(idx));
        m_filpar[idx].cooling_final_speed             = float(config.filament_cooling_final_speed.get_at(idx));
        m_filpar[idx].filament_stamping_loading_speed = float(config.filament_stamping_loading_speed.get_at(idx));
        m_filpar[idx].filament_stamping_distance      = float(config.filament_stamping_distance.get_at(idx));
    }

    m_filpar[idx].filament_area = float(
        (M_PI / 4.f) *
        pow(config.filament_diameter.get_at(idx), 2)); // all extruders are assumed to have the same filament diameter at this point
    // Mixed nozzle diameters (per-nozzle P2): the nozzle this filament prints through, not the
    // extruder with the filament's index (a filament may be assigned to another tool, or share one).
    float nozzle_diameter         = float(nozzle_diameter_for_filament(config, unsigned(idx) + 1));
    m_filpar[idx].nozzle_diameter = nozzle_diameter;
    m_filpar[idx].max_layer_height = WipeTower::filament_max_layer_height(config, idx);

    float max_vol_speed = float(
        get_value_at(config, config.filament_max_volumetric_speed, ConfigFlowDomain::Filament, filament_id));
    if (max_vol_speed > 0.f) // 0 = no limit
        m_filpar[idx].max_e_speed = (max_vol_speed / filament_area());
    m_filpar[idx].flow_table         = ResolvedFilamentFlow::uncached_adaptive_table(config, filament_id);
    m_filpar[idx].max_print_feedrate = float(60. * ResolvedFilamentFlow::uncached_max_print_speed(config, filament_id));

    // Structure width (FOrca 0b1f80cd22, AGPL-3.0): one width for the footprint, the box walls, the
    // brim, the sparse fill and the finish layer, so the tower stays one rectangle whatever tool prints
    // it. The forced wipe tower filament's nozzle when there is one, else the smallest nozzle registered:
    // the finish layer is printed by whichever tool is current, and the smallest width is safe for every
    // tool. Each tool's own ramming and wipe lines use tool_line_width(). With uniform nozzles this is
    // the value every set_extruder() call wrote before.
    {
        const float tool_pw     = nozzle_diameter * Width_To_Nozzle_Ratio;
        const bool  forced      = config.wipe_tower_filament > 0;
        const bool  is_wall     = forced && idx == size_t(config.wipe_tower_filament - 1);
        if (idx == 0 || is_wall || (!forced && tool_pw < m_perimeter_width))
            m_perimeter_width = tool_pw;
    }

    if (m_semm) {
        std::istringstream stream{config.filament_ramming_parameters.get_at(idx)};
        float              speed = 0.f;
        stream >> m_filpar[idx].ramming_line_width_multiplicator >> m_filpar[idx].ramming_step_multiplicator;
        m_filpar[idx].ramming_line_width_multiplicator /= 100;
        m_filpar[idx].ramming_step_multiplicator /= 100;
        while (stream >> speed)
            m_filpar[idx].ramming_speed.push_back(speed);
        // ramming_speed now contains speeds to be used for every 0.25s piece of the ramming line.
        // This allows to have the ramming flow variable. The 0.25s value is how it is saved in config
        // and the same time step has to be used when the ramming is performed.
    } else {
        // We will use the same variables internally, but the correspondence to the configuration options will be different.
        float vol  = float(get_value_at(config, config.filament_multitool_ramming_volume, ConfigFlowDomain::Filament, filament_id));
        float flow = float(get_value_at(config, config.filament_multitool_ramming_flow, ConfigFlowDomain::Filament, filament_id));
        m_filpar[idx].multitool_ramming =
            get_value_at(config, config.filament_multitool_ramming, ConfigFlowDomain::Filament, filament_id) && vol > 0.f &&
            flow > 0.f;
        m_filpar[idx].ramming_line_width_multiplicator = m_ramming_width_ratio;
        m_filpar[idx].ramming_step_multiplicator       = 1.;

        // Now the ramming speed vector. In this case it contains just one value (flow).
        // The time is calculated and saved separately. This is here so that the MM ramming
        // is not limited by the 0.25s granularity - it is not possible to create a SEMM-style
        // ramming_speed vector that would respect both the volume and flow (because of
        // rounding issues with small volumes and high flow).
        m_filpar[idx].ramming_speed.push_back(flow);
        m_filpar[idx].multitool_ramming_time = flow > 0.f ? vol / flow : 0.f;
        m_filpar[idx].multitool_ramming_volume = vol;
    }

    m_used_filament_length.resize(
        std::max(m_used_filament_length.size(), idx + 1)); // makes sure that the vector is big enough so we don't have to check later

    m_filpar[idx].retract_length     = config.retraction_length.get_at(idx);
    m_filpar[idx].retract_speed      = config.retraction_speed.get_at(idx);
    m_filpar[idx].retract_min_travel = config.retraction_minimum_travel.get_at(idx);

    m_filpar[idx].kind                  = TowerInterface::filament_kind(config, (unsigned int) idx);
    // Edge (material blocks): the category as the Type 1 tower and the footprint estimate read it.
    m_filpar[idx].category = WipeTower::adhesiveness_category(config.filament_adhesiveness_category.get_at(idx), m_filpar[idx].kind.type,
                                                              m_filpar[idx].kind.is_support);
    // D7: TPU, TPE and FLEX by type, or a filament put in the TPU adhesiveness category.
    m_filpar[idx].is_flexible = m_filpar[idx].category == 600 ||
                                WipeTower::adhesiveness_category(0, m_filpar[idx].kind.type, m_filpar[idx].kind.is_support) == 600;
    m_filpar[idx].multitool_ramming_config =
        get_value_at(config, config.filament_multitool_ramming, ConfigFlowDomain::Filament, filament_id);
    m_filpar[idx].interface_temperature = TowerInterface::interface_temperature(config.filament_tower_interface_print_temp.get_at(idx),
                                                                                config.nozzle_temperature_range_high.get_at(idx),
                                                                                m_filpar[idx].temperature);
    m_filpar[idx].run_in_distance       = std::max(0.f, float(config.filament_tower_interface_pre_extrusion_dist.get_at(idx)));
    m_filpar[idx].extra_prime_length    = std::max(0.f, float(config.filament_tower_interface_pre_extrusion_length.get_at(idx)));

    // Edge (U1 tower pre-cool, design 6.2, D4): the outgoing tool cools on the tower only where ooze prevention sets it
    // back (tower_precool_target()). Its travel time after the ram is read only with a target.
    m_filpar[idx].precool_target      = tower_precool_target(config, idx);
    m_filpar[idx].precool_travel_time = 0.f;
    if (m_filpar[idx].precool_target > 0 && !config.filament_ramming_travel_time.values.empty()) {
        // Nullable, per flow variant, like the Bambu tower's read (WipeTower.cpp set_extruder).
        const ConfigOptionFloatsNullable &opt = config.filament_ramming_travel_time;
        size_t                            i   = get_config_idx(config, ConfigFlowDomain::Filament, (unsigned int) idx);
        if (i >= opt.values.size())
            i = 0;
        if (!opt.is_nil(i) && !std::isnan(opt.values[i]))
            m_filpar[idx].precool_travel_time = std::max(0.f, float(opt.values[i]));
    }
    // Edge (tower cool phase 3): the computed dwell's inputs, read only with a target.
    m_filpar[idx].precool_idle_temperature = 0;
    m_filpar[idx].precool_cooling_rate     = 0.f;
    if (m_filpar[idx].precool_target > 0) {
        m_filpar[idx].precool_idle_temperature = config.idle_temperature.values.empty() ? 0 : config.idle_temperature.get_at(idx);
        m_filpar[idx].precool_cooling_rate     = tower_precool_cooling_rate(config, idx);
    }
}

int WipeTower2::tower_precool_temperature(int print_temperature, int target, int idle_temperature, int standby_delta)
{
    if (target <= 0)
        return 0;
    // OozePrevention::standby_temperature(): the idle temperature when set, else print temperature + delta (the caller
    // checked that one of the two is set, tower_precool_target()). OozePrevention::tower_precool() takes the larger.
    const int standby = idle_temperature != 0 ? idle_temperature : print_temperature + standby_delta;
    return std::max(target, standby);
}

float WipeTower2::tower_precool_dwell(int print_temperature, int precool_temperature, float cooling_rate, float cap, float* needed)
{
    float time = 0.f;
    if (precool_temperature > 0 && precool_temperature < print_temperature && cooling_rate > 0.f && std::isfinite(cooling_rate))
        time = float(print_temperature - precool_temperature) / cooling_rate;
    if (cap <= 0.f)
        time = 0.f; // 0 = no computed dwell (PR 2's tower pre-cool)
    if (needed != nullptr)
        *needed = time;
    return std::min(time, std::max(0.f, cap));
}

float WipeTower2::tower_precool_cooling_rate(const PrintConfig& config, size_t filament)
{
    // One value per tool (index 0 for every tool when the list is shorter), or one per extruder variant on a printer
    // whose list is packed by variant, as the Bambu pre-cooling pass reads it.
    const double rate = PreCooling::extruder_variant_value(config, config.hotend_cooling_rate.values, filament, 0.);
    return std::isfinite(rate) && rate > 0. ? float(rate) : 0.f;
}

float WipeTower2::tower_precool_dwell(const PrintConfig& config, size_t filament, int print_temperature, float* needed)
{
    const int target = tower_precool_target(config, filament);
    const int idle   = config.idle_temperature.values.empty() ? 0 : config.idle_temperature.get_at(filament);
    const int p      = tower_precool_temperature(print_temperature, target, idle, config.standby_temperature_delta.value);
    return tower_precool_dwell(print_temperature, p, tower_precool_cooling_rate(config, filament),
                               float(config.tower_precool_max_time.value), needed);
}

bool WipeTower2::tool_used_after_active_change(size_t tool) const
{
    // Without a planned change to look from, keep the dwell (a later use cannot be ruled out).
    if (m_layer_info == m_plan.end() || m_active_tool_change == nullptr)
        return true;
    const std::vector<WipeTowerInfo::ToolChange> &changes = m_layer_info->tool_changes;
    const WipeTowerInfo::ToolChange *const        begin   = changes.data();
    const WipeTowerInfo::ToolChange *const        end     = begin + changes.size();
    if (m_active_tool_change < begin || m_active_tool_change >= end)
        return true;
    for (const WipeTowerInfo::ToolChange *tc = m_active_tool_change + 1; tc < end; ++tc)
        if (tc->new_tool == tool)
            return true;
    for (auto it = m_layer_info + 1; it != m_plan.end(); ++it)
        for (const WipeTowerInfo::ToolChange &tc : it->tool_changes)
            if (tc.new_tool == tool)
                return true;
    return false;
}

int WipeTower2::tower_precool_target(const PrintConfig& config, size_t filament)
{
    // Ooze prevention is never on with SEMM (GCode::init_ooze_prevention()); OozePrevention::pre_toolchange() writes no
    // standby line with idle_temperature and standby_temperature_delta both 0, so there is nothing to pre-cool towards.
    if (!config.enable_pre_heating.value || !config.ooze_prevention.value || config.single_extruder_multi_material.value ||
        !tower_precool_printer(config, false))
        return 0;
    const int idle = config.idle_temperature.values.empty() ? 0 : config.idle_temperature.get_at(filament);
    if (idle == 0 && config.standby_temperature_delta.value == 0)
        return 0;
    const int target = config.filament_pre_cooling_temperature.values.empty() ? 0 : config.filament_pre_cooling_temperature.get_at(filament);
    return std::max(0, target);
}

// Returns gcode to prime the nozzles at the front edge of the print bed.
std::vector<WipeTower::ToolChangeResult> WipeTower2::prime(
    // print_z of the first layer.
    float initial_layer_print_height,
    // Extruder indices, in the order to be primed. The last extruder will later print the wipe tower brim, print brim and the object.
    const std::vector<unsigned int>& tools,
    // If true, the last priming are will be the same as the other priming areas, and the rest of the wipe will be performed inside the wipe
    // tower. If false, the last priming are will be large enough to wipe the last extruder sufficiently.
    bool /*last_wipe_inside_wipe_tower*/)
{
    this->set_layer(initial_layer_print_height, initial_layer_print_height, tools.size(), true, false);
    m_current_tool = tools.front();

    // The Prusa i3 MK2 has a working space of [0, -2.2] to [250, 210].
    // Due to the XYZ calibration, this working space may shrink slightly from all directions,
    // therefore the homing position is shifted inside the bed by 0.2 in the firmware to [0.2, -2.0].
    //	WipeTower::box_coordinates cleaning_box(xy(0.5f, - 1.5f), m_wipe_tower_width, wipe_area);

    float                      prime_section_width = std::min(0.9f * m_bed_width / tools.size(), 60.f);
    WipeTower::box_coordinates cleaning_box(Vec2f(0.02f * m_bed_width, 0.01f + m_perimeter_width / 2.f), prime_section_width, 100.f);
    if (m_bed_shape == CircularBed) {
        cleaning_box           = WipeTower::box_coordinates(Vec2f(0.f, 0.f), prime_section_width, 100.f);
        float total_width_half = tools.size() * prime_section_width / 2.f;
        cleaning_box.translate(-total_width_half,
                               -std::sqrt(std::max(0.f, std::pow(m_bed_width / 2, 2.f) - std::pow(1.05f * total_width_half, 2.f))));
    } else
        cleaning_box.translate(m_bed_bottom_left);

    std::vector<WipeTower::ToolChangeResult> results;

    // Iterate over all priming toolchanges and push respective ToolChangeResults into results vector.
    for (size_t idx_tool = 0; idx_tool < tools.size(); ++idx_tool) {
        size_t old_tool = m_current_tool;

        WipeTowerWriter2 writer(m_layer_height, m_perimeter_width, m_gcode_flavor, m_filpar, m_enable_arc_fitting, m_printer_model);
        writer.set_extrusion_flow(m_extrusion_flow).set_z(m_z_pos).set_initial_tool(m_current_tool);
        writer.set_is_prime(true);

        // This is the first toolchange - initiate priming
        if (idx_tool == 0) {
            writer
                .append(";--------------------\n"
                        "; CP PRIMING START\n")
                .append(";--------------------\n")
                .speed_override_backup()
                .speed_override(100)
                .set_initial_position(Vec2f::Zero()) // Always move to the starting position
                .travel(cleaning_box.ld, 7200);
            if (m_set_extruder_trimpot)
                writer.set_extruder_trimpot(750); // Increase the extruder driver current to allow fast ramming.
        } else
            writer.set_initial_position(results.back().end_pos);

        unsigned int tool = tools[idx_tool];
        m_left_to_right   = true;
        // Orca #15144: priming has no tower to park beside; with wait_for_temp_on_wipe_tower the tool
        // waits for its first layer temperature right at the priming line.
        toolchange_Change(writer, tool, m_filpar[tool].material, m_filpar[tool].first_layer_temperature,
                          false); // Select the tool, set a speed override for soluble and flex materials.
        toolchange_Load(writer, cleaning_box); // Prime the tool.
        if (idx_tool + 1 == tools.size()) {
            // Last tool should not be unloaded, but it should be wiped enough to become of a pure color.
            if (idx_tool == 0)
                toolchange_Wipe(writer, cleaning_box, wipe_volumes[tools[idx_tool]][tool]);
            else
                toolchange_Wipe(writer, cleaning_box, wipe_volumes[tools[idx_tool - 1]][tool]);
        } else {
            // Ram the hot material out of the melt zone, retract the filament into the cooling tubes and let it cool.
            // writer.travel(writer.x(), writer.y() + m_perimeter_width, 7200);
            toolchange_Wipe(writer, cleaning_box, 20.f);
            WipeTower::box_coordinates box = cleaning_box;
            box.translate(0.f, writer.y() - cleaning_box.ld.y() + m_perimeter_width);
            toolchange_Unload(writer, box, m_filpar[m_current_tool].material, m_filpar[m_current_tool].first_layer_temperature,
                              m_filpar[tools[idx_tool + 1]].first_layer_temperature);
            cleaning_box.translate(prime_section_width, 0.f);
            writer.travel(cleaning_box.ld, 7200);
        }
        ++m_num_tool_changes;

        // Ask our writer about how much material was consumed:
        if (m_current_tool < m_used_filament_length.size())
            m_used_filament_length[m_current_tool] += writer.get_and_reset_used_filament_length();

        // This is the last priming toolchange - finish priming
        if (idx_tool + 1 == tools.size()) {
            // Reset the extruder current to a normal value.
            if (m_set_extruder_trimpot)
                writer.set_extruder_trimpot(550);
            writer.speed_override_restore()
                .feedrate(m_travel_speed * 60.f)
                .flush_planner_queue()
                .reset_extruder()
                .append("; CP PRIMING END\n"
                        ";------------------\n"
                        "\n\n");
        }

        results.emplace_back(construct_tcr(writer, true, old_tool, true));
    }

    m_old_temperature = -1; // If the priming is turned off in config, the temperature changing commands will not actually appear
                            // in the output gcode - we should not remember emitting them (we will output them twice in the worst case)

    return results;
}

WipeTower::ToolChangeResult WipeTower2::emit_planned_tool_change(const WipeTowerInfo::ToolChange *tool_change)
{
    if (tool_change != nullptr && m_current_tool != tool_change->old_tool) {
        BOOST_LOG_TRIVIAL(warning) << "Wipe tower tool state mismatch, realigning to planned toolchange"
                                   << " layer_z=" << (m_layer_info != m_plan.end() ? m_layer_info->z : -1.f)
                                   << " current_tool=" << m_current_tool
                                   << " planned_old_tool=" << tool_change->old_tool
                                   << " planned_new_tool=" << tool_change->new_tool;
        m_current_tool = tool_change->old_tool;
    }

    const size_t tool     = tool_change != nullptr ? tool_change->new_tool : LEGACY_NO_TOOL;
    const size_t old_tool = m_current_tool;
    float wipe_area    = 0.f;
    float wipe_volume  = 0.f;

    if (tool_change != nullptr) {
        wipe_volume = tool_change->wipe_volume;
        wipe_area   = tool_change->required_depth;
    }

    // Edge (material blocks): the box starts at the change's own cursor in its band (plan_material_blocks()).
    const bool blocked = m_blocks_active && tool_change != nullptr;
    const bool split   = blocked && tool_change->block_split;
    if (blocked)
        m_depth_traversed = tool_change->block_ram_y;
    if (m_blocks_active && tool_change == nullptr && m_block_final_band >= 0 && size_t(m_block_final_band) < m_block_start.size()) {
        // Edge (material blocks, PR 2): the end-of-print unload rams into the last filament's band. Its layer is laid
        // as the tower's last one is (generate() does not turn it again), so the band is where that layer lays it;
        // plan_material_blocks() made the band deep enough for the ram.
        // D3 follow-up: in that layer's own frame (its live depth and shift; the last filament's band is live there).
        const size_t band   = size_t(m_block_final_band);
        const bool   turned = (m_plan.size() - 1) % 2 == 0;
        const float  depth  = m_block_layer_depth.empty() ? m_block_total : m_block_layer_depth.back();
        m_depth_traversed   = turned ? depth - m_block_start[band] - m_block_depth[band] : m_block_start[band];
        m_y_shift           = m_block_layer_shift.empty() ? 0.f : m_block_layer_shift.back();
    }

    WipeTower::box_coordinates cleaning_box(Vec2f(m_perimeter_width / 2.f, m_perimeter_width / 2.f), m_wipe_tower_width - m_perimeter_width,
                                            (!is_no_tool_sentinel(tool) ? wipe_area + m_depth_traversed - 0.5f * m_perimeter_width :
                                                                          m_wipe_tower_depth - m_perimeter_width));
    // A split change rams in cleaning_box (the old filament's band: only its start and x edges are read) and
    // wipes in a box of its own, in the new filament's band. Every other change wipes in cleaning_box.
    WipeTower::box_coordinates wipe_box = cleaning_box;
    if (split)
        wipe_box = WipeTower::box_coordinates(Vec2f(m_perimeter_width / 2.f, m_perimeter_width / 2.f), m_wipe_tower_width - m_perimeter_width,
                                              tool_change->block_wipe_y + tool_change->block_wipe_depth - 0.5f * m_perimeter_width);

    WipeTowerWriter2 writer(m_layer_height, m_perimeter_width, m_gcode_flavor, m_filpar, m_enable_arc_fitting, m_printer_model);
    writer.set_origin_offset(m_rib_offset) // Orca #15035
        .set_extrusion_flow(m_extrusion_flow)
        .set_z(m_z_pos)
        .set_initial_tool(m_current_tool)
        .set_y_shift(m_y_shift + (!is_no_tool_sentinel(tool) && (m_current_shape == SHAPE_REVERSED) ?
                                      m_layer_info->depth - m_layer_info->toolchanges_depth() :
                                      0.f))
        .append(";--------------------\n"
                "; CP TOOLCHANGE START\n");

    if (!is_no_tool_sentinel(tool)) {
        writer.comment_with_value(" toolchange #", m_num_tool_changes + 1); // the number is zero-based
        writer
            .append(std::string("; material : " + (m_current_tool < m_filpar.size() ? m_filpar[m_current_tool].material : "(NONE)") +
                                " -> " + m_filpar[tool].material + "\n")
                        .c_str())
            .append(";--------------------\n");
    }

    writer.speed_override_backup();
    writer.speed_override(100);

    Vec2f initial_position = cleaning_box.ld + Vec2f(0.f, m_depth_traversed);
    writer.set_initial_position(initial_position, m_wipe_tower_width, m_wipe_tower_depth, m_internal_rotation);

    // Increase the extruder driver current to allow fast ramming.
    if (m_set_extruder_trimpot)
        writer.set_extruder_trimpot(750);

    m_active_tool_change = tool_change;
    // Orca #15035: m_current_tool is still the old tool here.
    m_whole_row_wipe = !is_no_tool_sentinel(tool) && !tool_ramming_enabled(m_current_tool);

    // Ram the hot material out of the melt zone, retract the filament into the cooling tubes and let it cool.
    if (!is_no_tool_sentinel(tool)) { // This is not the last change.
        writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n");
        auto new_tool_temp = is_first_layer() ? m_filpar[tool].first_layer_temperature : m_filpar[tool].temperature;
        toolchange_Unload(writer, cleaning_box, m_filpar[m_current_tool].material,
                          (is_first_layer() ? m_filpar[m_current_tool].first_layer_temperature : m_filpar[m_current_tool].temperature),
                          new_tool_temp, true /* Edge: tower pre-cool */);
        if (split) {
            // Edge (material blocks): the new filament comes back on its own band. The writer is only moved
            // there (no G-code): the old tool's tool-change retraction happens where its ram ended, in its own
            // band, and toolchange_Change()'s positioning move after the change takes the new tool, still
            // retracted, to its band, where it deretracts, loads and wipes. No unretracted old nozzle crosses
            // the tower. The wipe is on fresh rows, placed as a box without a ram (Orca #15035's whole-row
            // wipe; banded_first_wipe_row_y()), the perimeter width taken off again below.
            // PR 2: the wipe starts at the end of its first row, on the side the ram ended (the side
            // get_all_wall_skip_points() cut the wall gap on), and runs the whole row: the rows were planned whole, so
            // the purge gets all of them (a SEMM ram ends anywhere along its row; a wipe started there would lose the
            // part of its first row behind it, or the whole row next to the edge).
            m_depth_traversed  = tool_change->block_wipe_y;
            const bool left    = predict_ramming_end_x(int(tool_change->old_tool), m_layer_info->height) < m_wipe_tower_width / 2.f;
            const float row_x  = left ? cleaning_box.ld.x() + m_perimeter_width : cleaning_box.rd.x() - m_perimeter_width;
            m_left_to_right    = left;
            writer.append("; CP TOOLCHANGE MATERIAL BAND\n")
                .set_position(Vec2f(row_x, banded_first_wipe_row_y(*tool_change, is_first_layer()) + m_perimeter_width));
            m_whole_row_wipe = true;
        }
        const bool at_interface = tool_change != nullptr && tool_change->is_interface;
        // Orca #15144: wait-at-tower target. The tower interface temperature when interface_before_wipe
        // would raise it on this change (Edge's #119 interface; upstream's own interface boost is a
        // different implementation), otherwise the print temperature (nozzle_temperature == 0 means
        // "use the first layer temperature").
        const FilamentParameters &new_fp = m_filpar[tool];
        const int wait_for_temp = at_interface && m_interface.temp && new_fp.interface_temperature > 0 &&
                                          new_fp.interface_temperature != new_fp.temperature ?
                                      new_fp.interface_temperature :
                                      (is_first_layer() || new_fp.temperature == 0 ? new_fp.first_layer_temperature : new_fp.temperature);
        toolchange_Change(writer, tool, m_filpar[tool].material, wait_for_temp,
                          true); // Change the tool, set a speed override for soluble and flex materials.
        toolchange_Load(writer, wipe_box);
        writer.travel(writer.x(), writer.y() - m_perimeter_width); // cooling and loading were done a bit down the road
        if (at_interface)
            interface_before_wipe(writer, *tool_change);
        toolchange_Wipe(writer, wipe_box, wipe_volume); // Wipe the newly loaded filament until the end of the assigned wipe area.
        if (at_interface)
            interface_after_wipe(writer, *tool_change);
        writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n");
        ++m_num_tool_changes;
    } else
        toolchange_Unload(writer, cleaning_box, m_filpar[m_current_tool].material, m_filpar[m_current_tool].temperature,
                          m_filpar[m_current_tool].temperature);

    m_active_tool_change = nullptr;
    m_whole_row_wipe     = false;
    m_depth_traversed += wipe_area;

    if (m_set_extruder_trimpot)
        writer.set_extruder_trimpot(550); // Reset the extruder current to a normal value.
    writer.speed_override_restore();
    writer.feedrate(m_travel_speed * 60.f)
        .flush_planner_queue()
        .reset_extruder()
        .append("; CP TOOLCHANGE END\n"
                ";------------------\n"
                "\n\n");

    // Ask our writer about how much material was consumed:
    if (m_current_tool < m_used_filament_length.size())
        m_used_filament_length[m_current_tool] += writer.get_and_reset_used_filament_length();

    WipeTower::ToolChangeResult result = construct_tcr(writer, false, old_tool, false);
    result.purge_volume                = wipe_volume;
    // Edge (U1 tower pre-cool, D5): the unload travelled on the tower with no ram; GCode goes to the tower first.
    result.precool_visit               = m_precool_visit;
    m_precool_visit                    = false;
    // The gap get_all_wall_skip_points() cut into this layer's wall for this tool change: level with
    // it, a line in from the block's start on the gap's side (the column the block's first moves take),
    // in the frame the writer emits (as start_pos). Not for the Local-Z changes, which have no gap of
    // their own.
    if (m_use_gap_wall && tool_change != nullptr && m_layer_info != m_plan.end()) {
        const auto  &changes  = m_layer_info->tool_changes;
        const size_t layer_id = size_t(m_layer_info - m_plan.begin());
        if (!changes.empty() && tool_change >= changes.data() && tool_change < changes.data() + changes.size() &&
            layer_id < m_wall_skip_points.size() && size_t(tool_change - changes.data()) < m_wall_skip_points[layer_id].size()) {
            const Vec2f &gap = m_wall_skip_points[layer_id][size_t(tool_change - changes.data())];
            const float  in  = initial_position.x() + m_perimeter_width;
            const float  x   = gap.x() < m_wipe_tower_width / 2.f ? in : m_wipe_tower_width - in;
            result.gap_entry     = writer.rotate(Vec2f(x, gap.y()));
            result.has_gap_entry = true;
        }
    }
    return result;
}

WipeTower::ToolChangeResult WipeTower2::tool_change(size_t tool)
{
    const WipeTowerInfo::ToolChange *planned_tool_change = nullptr;
    if (!is_no_tool_sentinel(tool)) {
        for (const WipeTowerInfo::ToolChange &entry : m_layer_info->tool_changes) {
            if (entry.old_tool == m_current_tool && entry.new_tool == tool) {
                planned_tool_change = &entry;
                break;
            }
        }
        if (planned_tool_change == nullptr) {
            for (const WipeTowerInfo::ToolChange &entry : m_layer_info->tool_changes) {
                if (entry.new_tool == tool) {
                    planned_tool_change = &entry;
                    break;
                }
            }
        }
        if (planned_tool_change == nullptr) {
            std::ostringstream planned_sequence;
            for (size_t idx = 0; idx < m_layer_info->tool_changes.size(); ++idx) {
                if (idx != 0)
                    planned_sequence << ",";
                planned_sequence << m_layer_info->tool_changes[idx].old_tool << "->" << m_layer_info->tool_changes[idx].new_tool;
            }
            BOOST_LOG_TRIVIAL(error) << "Wipe tower toolchange not found in plan"
                                     << " layer_z=" << (m_layer_info != m_plan.end() ? m_layer_info->z : -1.f)
                                     << " current_tool=" << m_current_tool
                                     << " requested_new_tool=" << tool
                                     << " planned_sequence=[" << planned_sequence.str() << "]";
            return {};
        }
    }

    return emit_planned_tool_change(planned_tool_change);
}

WipeTower::ToolChangeResult WipeTower2::local_z_tool_change(size_t new_tool,
                                                            const WipeTower::box_coordinates& cleaning_box,
                                                            float wipe_volume)
{
    const size_t old_tool = m_current_tool;

    WipeTowerWriter2 writer(m_layer_height, m_perimeter_width, m_gcode_flavor, m_filpar, m_enable_arc_fitting, m_printer_model);
    writer.set_origin_offset(m_rib_offset) // Orca #15035
        .set_extrusion_flow(m_extrusion_flow)
        .set_z(m_z_pos)
        .set_initial_tool(m_current_tool)
        .append(";--------------------\n"
                "; CP TOOLCHANGE START\n");

    writer.comment_with_value(" toolchange #", m_num_tool_changes + 1);
    writer.append(std::string("; material : " + (m_current_tool < m_filpar.size() ? m_filpar[m_current_tool].material : "(NONE)") + " -> " +
                              m_filpar[new_tool].material + "\n")
                      .c_str())
        .append(";--------------------\n");
    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n");

    writer.speed_override_backup();
    writer.speed_override(100);
    writer.set_initial_position(cleaning_box.ld, m_wipe_tower_width, m_wipe_tower_depth, 0.f);

    if (m_set_extruder_trimpot)
        writer.set_extruder_trimpot(750);

    const int old_tool_temp = is_first_layer() ? m_filpar[m_current_tool].first_layer_temperature : m_filpar[m_current_tool].temperature;
    const int new_tool_temp = is_first_layer() ? m_filpar[new_tool].first_layer_temperature : m_filpar[new_tool].temperature;

    m_local_z_new_tool = int(new_tool);
    toolchange_Unload(writer, cleaning_box, m_filpar[m_current_tool].material, old_tool_temp, new_tool_temp);
    m_local_z_new_tool = -1;
    // Orca #15144 (Edge Local-Z): this mini tower knows only its reserve slot, not where it sits on the
    // bed, so with wait_for_temp_on_wipe_tower it waits in place, over the slot, instead of parking.
    toolchange_Change(writer, new_tool, m_filpar[new_tool].material,
                      new_tool_temp > 0 ? new_tool_temp : m_filpar[new_tool].first_layer_temperature, false);
    toolchange_Load(writer, cleaning_box);
    writer.travel(writer.x(), writer.y() - tool_line_width(m_current_tool) * m_filpar[m_current_tool].ramming_line_width_multiplicator);
    toolchange_Wipe(writer, cleaning_box, wipe_volume);
    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n");

    ++m_num_tool_changes;

    if (m_set_extruder_trimpot)
        writer.set_extruder_trimpot(550);
    writer.speed_override_restore();
    writer.feedrate(m_travel_speed * 60.f)
        .flush_planner_queue()
        .reset_extruder()
        .append("; CP TOOLCHANGE END\n"
                ";------------------\n"
                "\n\n");

    if (m_current_tool < m_used_filament_length.size())
        m_used_filament_length[m_current_tool] += writer.get_and_reset_used_filament_length();

    // toolchange_Change already updated m_current_tool, but be explicit
    // so construct_tcr returns the correct new_tool for the caller.
    m_current_tool = new_tool;

    WipeTower::ToolChangeResult result = construct_tcr(writer, false, old_tool, false);
    result.purge_volume                = wipe_volume;
    return result;
}

float WipeTower2::predict_ramming_end_x(int old_tool, float layer_height) const
{
    // FOrca 0b1f80cd22 (AGPL-3.0): the outgoing tool rams at its own width.
    float line_width = tool_line_width(size_t(old_tool)) * m_filpar[old_tool].ramming_line_width_multiplicator;

    // Same xl/xr as Unload, using actual ramming line_width for the offset
    float xl = m_perimeter_width / 2.f + 1.f * line_width;
    float xr = m_wipe_tower_width - m_perimeter_width / 2.f - 1.f * line_width;

    // Same condition as Unload (L1654)
    bool do_ramming = (m_semm && m_enable_filament_ramming) || m_filpar[old_tool].multitool_ramming;
    if (!do_ramming)
        return xl; // nozzle stays at ramming_start_pos

    // Non-SEMM: compute actual total ramming length from volume, then determine end position by parity of full lines
    if (!m_semm && m_filpar[old_tool].multitool_ramming) {
        float cross_sect  = layer_height * (line_width - layer_height * (1.f - (float)M_PI / 4.f));
        float total_len   = cross_sect > 0.f ? m_filpar[old_tool].multitool_ramming_volume / cross_sect : 0.f;
        float tower_width = xr - xl;
        if (tower_width <= WT_EPSILON)
            return xr;
        int   full_lines  = (int)(total_len / tower_width);
        float remainder   = total_len - full_lines * tower_width;
        // even full_lines → last partial line goes right → end at xl + remainder
        // odd full_lines  → last partial line goes left  → end at xr - remainder
        return (full_lines % 2 == 0) ? (xl + remainder) : (xr - remainder);
    }

    // SEMM: ramming_speed.size() equals number of lines; odd → ends at xr, even → ends at xl
    int N = (int) m_filpar[old_tool].ramming_speed.size();
    return (N % 2 == 1) ? xr : xl;
}

// Edge (U1 tower pre-cool, design 6.3 row 5): no-extrusion travel along the current row of the tower for `seconds`,
// while the outgoing tool cools (the Bambu tower's reverse travel after its ram, WipeTower.cpp). Back and forth between
// where the ram ended and the farther end of the row, an even number of passes, so the head ends where it started and
// the rest of the tool change is unchanged. At most the travel speed; slower when the row is short for the time.
void WipeTower2::precool_travel_moves(WipeTowerWriter2& writer, float xl, float xr, float seconds, float max_speed_mm_s) const
{
    const float x0 = writer.x();
    const float y  = writer.y();
    // The farther end: a short ram (first layer) ends near one edge, and shuttling a couple of millimetres twenty
    // times at a crawl would keep the nozzle over one spot.
    const float x_far = std::abs(xl - x0) >= std::abs(xr - x0) ? xl : xr;
    const float length = std::abs(x_far - x0);
    if (seconds <= 0.f || length < 1.f)
        return;
    // Edge (consistent layer time PR 5): the pass count and feed rate are the shuttle's (MinLayerTimePause::shuttle()),
    // which the time tower's wait uses too.
    const MinLayerTimePause::Shuttle run = MinLayerTimePause::shuttle(seconds, length, max_speed_mm_s);
    writer.append("; tower pre-cool travel\n");
    for (int pass = 0; pass < run.passes; ++pass)
        writer.travel(pass % 2 == 0 ? x_far : x0, y, run.feedrate);
}

// Edge (consistent layer time PR 5): WipeTower::time_tower_conditioning_rate().
float WipeTower2::time_tower_conditioning_rate() const
{
    // The part layers this tower layer covers: print_z in (m_z_pos - layer height, m_z_pos].
    float covered = 0.f, slowest = 0.f;
    for (const auto &[z, rate] : m_time_tower_conditioning) {
        if (rate <= 0.f)
            continue;
        slowest = slowest > 0.f ? std::min(slowest, rate) : rate;
        if (z > m_z_pos - m_layer_height + WT_EPSILON && z <= m_z_pos + WT_EPSILON)
            covered = covered > 0.f ? std::min(covered, rate) : rate;
    }
    return covered > 0.f ? covered : slowest;
}

void WipeTower2::apply_time_tower_depth()
{
    if (!m_time_tower || m_plan.empty())
        return;
    // One depth on every layer (no tool change narrows or widens it), at least the height-based stability minimum
    // the pre-slice estimate reserves (estimate_wipe_tower_footprint(): the idle depth, min_depth_per_height_type2).
    const float depth = std::max(m_wipe_tower_depth, WipeTower::get_limit_depth_by_height(m_wipe_tower_height, true));
    for (WipeTowerInfo &layer : m_plan)
        layer.depth = std::max(layer.depth, depth - m_perimeter_width);
    m_wipe_tower_depth = depth;
}

Polygons WipeTower2::time_tower_loops(const Polygon &wall) const
{
    // WipeTower::time_tower_loops(): a loop every line width inward; a loop that would be shorter than a few lines (the
    // tower is too small for it) ends the list.
    Polygons loops;
    if (!m_time_tower || wall.points.size() < 3)
        return loops;
    for (int k = 1; k <= m_time_tower_loops; ++k) {
        Polygons inner = offset(wall, -float(scale_(double(k) * m_perimeter_width)), jtMiter, 3.);
        if (inner.empty())
            break;
        auto biggest = std::max_element(inner.begin(), inner.end(), [](const Polygon &a, const Polygon &b) { return a.area() < b.area(); });
        if (biggest->area() <= 0. || biggest->length() < scale_(4. * m_perimeter_width))
            break;
        loops.emplace_back(std::move(*biggest));
    }
    return loops;
}

// Ram the hot material out of the melt zone, retract the filament into the cooling tubes and let it cool.
void WipeTower2::toolchange_Unload(WipeTowerWriter2&                 writer,
                                   const WipeTower::box_coordinates& cleaning_box,
                                   const std::string&                current_material,
                                   const int                         old_temperature,
                                   const int                         new_temperature,
                                   bool                              tower_precool)
{
    float xl = cleaning_box.ld.x() + 1.f * m_perimeter_width;
    float xr = cleaning_box.rd.x() - 1.f * m_perimeter_width;

    // FOrca 0b1f80cd22 (AGPL-3.0): ramming is done by the OUTGOING tool (m_current_tool here), so the
    // ramming line is sized for that tool's nozzle. The ramming E is volumetric, so only the line length
    // depends on this width; the box edges (xl / xr) stay on the structure width.
    const float line_width = tool_line_width(m_current_tool) *
                             m_filpar[m_current_tool].ramming_line_width_multiplicator; // desired ramming line thickness
    const float y_step = line_width * m_filpar[m_current_tool].ramming_step_multiplicator *
                         m_extra_spacing_ramming; // spacing between lines in mm

    const Vec2f ramming_start_pos = Vec2f(xl, cleaning_box.ld.y() + m_depth_traversed + y_step / 2.f);

    writer.append("; CP TOOLCHANGE UNLOAD\n").change_analyzer_line_width(line_width);

    unsigned i      = 0;       // iterates through ramming_speed
    m_left_to_right = true;    // current direction of ramming
    float remaining = xr - xl; // keeps track of distance to the next turnaround
    float e_done    = 0;       // measures E move done from each segment

    // Orca: Do ramming when SEMM and ramming is enabled or when multi tool head when ramming is enabled on the multi tool.
    const bool do_ramming   = (m_semm && m_enable_filament_ramming) || m_filpar[m_current_tool].multitool_ramming;
    const bool cold_ramming = m_is_mk4mmu3;
    // The ram's pressure advance is set back only by the slicer's own G-code. A filament whose pressure
    // advance lives in the firmware or the start G-code keeps it: nothing could restore that value.
    const bool change_pressure = m_change_pressure && m_filpar[m_current_tool].pressure_advance_reset;

    bool is_over_tower_height = false;
    if (!m_final_purge_on_tower && m_plan.size() > 0 && m_num_layer_changes == m_plan.size()) {
        is_over_tower_height = true;
    }
    // One-layer towers reset the layer counter in set_layer, so the height guard
    // above never fires. The no-drop variant sets suppress_ramming instead.
    if (m_suppress_ramming)
        is_over_tower_height = true;

    // Edge (U1 tower pre-cool, design 6.2-6.4, D4/D5): on a real tool change of a tool changer, the outgoing tool is told
    // to cool to its filament's precooling target as soon as it is at the tower, before its ram, and may travel over the
    // tower afterwards for its travel time while it cools. GCode (append_tcr2) fills [tower_precool_gcode] with
    // "M400" and "M104 S<max(target, standby)> T<tool> ;cooldown tower pre-cool", or nothing; ooze prevention's standby
    // line still follows at the change. A tool with no ram visits the tower only for a travel time (precool_visit).
    //
    // Edge (tower cool phase 3, design 5.1/5.2, D4/D7/D12): the travel after the ram also gets the time the nozzle needs to
    // cool from the print temperature to P (the pre-cool line's temperature) at the printer's hotend_cooling_rate, at most
    // tower_precool_max_time, before the filament's travel time; not on the tool's last use (its heater goes off after
    // the change), and not once the tower is finished. Cap or rate 0: PR 2's output.
    const FilamentParameters &old_fp        = m_filpar[m_current_tool];
    const bool                precool_cools = tower_precool && !m_semm && old_fp.precool_target > 0 && old_fp.precool_target < old_temperature;
    float                     precool_dwell = 0.f;
    if (precool_cools && !is_over_tower_height && m_precool_max_time > 0.f && old_fp.precool_cooling_rate > 0.f &&
        tool_used_after_active_change(m_current_tool))
        precool_dwell = tower_precool_dwell(old_temperature,
                                            tower_precool_temperature(old_temperature, old_fp.precool_target,
                                                                      old_fp.precool_idle_temperature, m_standby_temperature_delta),
                                            old_fp.precool_cooling_rate, m_precool_max_time);
    const float               precool_time   = precool_dwell + old_fp.precool_travel_time;
    const bool                precool_travel = precool_cools && precool_time > 0.f && !is_over_tower_height;
    const bool                precool        = precool_cools && (do_ramming || precool_travel);
    m_precool_visit                          = precool_travel && !do_ramming;
    if (precool)
        writer.append("[tower_precool_gcode]\n");

    if (do_ramming) {
        writer.travel(ramming_start_pos); // move to starting position
        if (!m_is_mk4mmu3) {
            if (change_pressure) {
                writer.disable_linear_advance_value(m_change_pressure_value);
            }
        }

        if (cold_ramming)
            writer.set_extruder_temp(old_temperature - 20);
    } else if (m_precool_visit)
        writer.travel(ramming_start_pos); // Edge: the pre-cool travel below starts where a ram would
    else
        writer.set_position(ramming_start_pos);

    // if the ending point of the ram would end up in mid air, align it with the end of the wipe tower:
    // Edge (material blocks): not on a banded tower, whose boxes are not one stack from the front (every band
    // keeps its depth on every layer, so no ram ends above air).
    if (do_ramming && !m_blocks_active &&
        (m_layer_info > m_plan.begin() && m_layer_info < m_plan.end() && (m_layer_info - 1 != m_plan.begin() || !m_adhesion))) {
        // this is y of the center of previous sparse infill border
        float sparse_beginning_y = 0.f;
        if (m_current_shape == SHAPE_REVERSED)
            sparse_beginning_y += ((m_layer_info - 1)->depth - (m_layer_info - 1)->toolchanges_depth()) -
                                  ((m_layer_info)->depth - (m_layer_info)->toolchanges_depth());
        else
            sparse_beginning_y += (m_layer_info - 1)->toolchanges_depth() + m_perimeter_width;

        if (m_active_tool_change != nullptr) {
            float ramming_end_y = cumulative_toolchange_depth_before(m_active_tool_change) + m_active_tool_change->ramming_depth;
            ramming_end_y -= (y_step / m_extra_spacing_ramming - line_width) / 2.f; // center of final ramming line

            if ((m_current_shape == SHAPE_REVERSED && ramming_end_y < sparse_beginning_y - 0.5f * m_perimeter_width) ||
                (m_current_shape == SHAPE_NORMAL && ramming_end_y > sparse_beginning_y + 0.5f * m_perimeter_width)) {
                writer.extrude(xl + m_active_tool_change->first_wipe_line - 1.f * line_width, writer.y());
                remaining -= m_active_tool_change->first_wipe_line - 1.f * line_width;
            }
        }
    }

    if (m_is_mk4mmu3) {
        writer.switch_filament_monitoring(false);
        writer.wait(1.5f);
    }

    // now the ramming itself (is_over_tower_height is set above):
    while (do_ramming && i < m_filpar[m_current_tool].ramming_speed.size() && !is_over_tower_height) {
        // The time step is different for SEMM ramming and the MM ramming. See comments in set_extruder() for details.
        const float time_step = m_semm ? 0.25f : m_filpar[m_current_tool].multitool_ramming_time;

        const float x    = volume_to_length(m_filpar[m_current_tool].ramming_speed[i] * time_step, line_width, m_layer_height);
        const float e    = m_filpar[m_current_tool].ramming_speed[i] * time_step / filament_area(); // transform volume per sec to E move;
        const float dist = std::min(x - e_done, remaining);
        const float actual_time = dist / x * time_step;
        writer.ram(writer.x(), writer.x() + (m_left_to_right ? 1.f : -1.f) * dist, 0.f, 0.f, e * (dist / x), dist / (actual_time / 60.f));
        remaining -= dist;

        if (remaining < WT_EPSILON) { // we reached a turning point
            writer.travel(writer.x(), writer.y() + y_step, 7200);
            m_left_to_right = !m_left_to_right;
            remaining       = xr - xl;
        }
        e_done += dist;                // subtract what was actually done
        if (e_done > x - WT_EPSILON) { // current segment finished
            ++i;
            e_done = 0;
        }
    }
    if (precool_travel) {
        // Edge (tower cool phase 3): over first-layer lines the computed dwell keeps to the first layer's travel speed.
        const float max_speed = precool_dwell > 0.f && is_first_layer() ? std::min(m_travel_speed, m_first_layer_travel_speed) : m_travel_speed;
        precool_travel_moves(writer, xl, xr, precool_time, max_speed);
    }
    Vec2f end_of_ramming(writer.x(), writer.y());
    writer.change_analyzer_line_width(m_perimeter_width); // so the next lines are not affected by ramming_line_width_multiplier

    // Retraction:
    if (m_enable_filament_ramming)
        writer.append("; Ramming start\n");

    float old_x         = writer.x();
    float turning_point = (!m_left_to_right ? xl : xr);
    if (m_enable_filament_ramming && m_semm && (m_cooling_tube_retraction != 0 || m_cooling_tube_length != 0)) {
        writer.append("; Retract(unload)\n");
        float total_retraction_distance = m_cooling_tube_retraction + m_cooling_tube_length / 2.f -
                                          15.f; // the 15mm is reserved for the first part after ramming
        writer.suppress_preview()
            .retract(15.f, m_filpar[m_current_tool].unloading_speed_start * 60.f) // feedrate 5000mm/min = 83mm/s
            .retract(0.70f * total_retraction_distance, 1.0f * m_filpar[m_current_tool].unloading_speed * 60.f)
            .retract(0.20f * total_retraction_distance, 0.5f * m_filpar[m_current_tool].unloading_speed * 60.f)
            .retract(0.10f * total_retraction_distance, 0.3f * m_filpar[m_current_tool].unloading_speed * 60.f)
            .resume_preview();
    }

    const int& number_of_cooling_moves = m_filpar[m_current_tool].cooling_moves;
    const bool cooling_will_happen     = m_enable_filament_ramming && m_semm && number_of_cooling_moves > 0 && m_cooling_tube_length != 0;
    bool       change_temp_later       = false;

    // Wipe tower should only change temperature with single extruder MM. Otherwise, all temperatures should
    // be already set and there is no need to change anything. Also, the temperature could be changed
    // for wrong extruder.
    if (m_semm) {
        if (new_temperature != 0 &&
            (new_temperature != m_old_temperature || is_first_layer() || cold_ramming)) { // Set the extruder temperature, but don't wait.
            // If the required temperature is the same as last time, don't emit the M104 again (if user adjusted the value, it would be
            // reset) However, always change temperatures on the first layer (this is to avoid issues with priming lines turned off).
            if (cold_ramming && cooling_will_happen)
                change_temp_later = true;
            else
                writer.set_extruder_temp(new_temperature, false);
            m_old_temperature = new_temperature;
        }
    }

    // Cooling:
    if (cooling_will_happen) {
        writer.append("; Cooling\n");
        const float& initial_speed = m_filpar[m_current_tool].cooling_initial_speed;
        const float& final_speed   = m_filpar[m_current_tool].cooling_final_speed;

        float speed_inc = (final_speed - initial_speed) / (2.f * number_of_cooling_moves - 1.f);

        if (m_is_mk4mmu3) {
            if (change_pressure) {
                writer.disable_linear_advance_value(m_change_pressure_value);
            }
        }

        writer.suppress_preview().travel(writer.x(), writer.y() + y_step);
        old_x                 = writer.x();
        turning_point         = xr - old_x > old_x - xl ? xr : xl;
        float stamping_dist_e = m_filpar[m_current_tool].filament_stamping_distance + m_cooling_tube_length / 2.f;

        for (int i = 0; i < number_of_cooling_moves; ++i) {
            // Stamping - happens after every cooling move except for the last one.
            if (i > 0 && m_filpar[m_current_tool].filament_stamping_distance != 0) {
                // Stamping turning point shall be no farther than 20mm from the current nozzle position:
                float stamping_turning_point = std::clamp(old_x + 20.f * (turning_point - old_x > 0.f ? 1.f : -1.f), xl, xr);

                // Only last 5mm will be done with the fast x travel. The point is to spread possible blobs
                // along the whole wipe tower.
                if (stamping_dist_e > 5) {
                    float cent = writer.x();
                    writer.load_move_x_advanced(stamping_turning_point, (stamping_dist_e - 5),
                                                m_filpar[m_current_tool].filament_stamping_loading_speed, 200);
                    writer.load_move_x_advanced(cent, 5, m_filpar[m_current_tool].filament_stamping_loading_speed, m_travel_speed);
                    writer.travel(cent, writer.y());
                } else
                    writer.load_move_x_advanced_there_and_back(stamping_turning_point, stamping_dist_e,
                                                               m_filpar[m_current_tool].filament_stamping_loading_speed, m_travel_speed);

                // Retract while the print head is stationary, so if there is a blob, it is not dragged along.
                writer.retract(stamping_dist_e, m_filpar[m_current_tool].unloading_speed * 60.f);
            }

            if (i == number_of_cooling_moves - 1 && change_temp_later) {
                // If cold_ramming, the temperature change should be done before the last cooling move.
                writer.set_extruder_temp(new_temperature, false);
            }

            float speed = initial_speed + speed_inc * 2 * i;
            writer.load_move_x_advanced(turning_point, m_cooling_tube_length, speed);
            speed += speed_inc;
            writer.load_move_x_advanced(old_x, -m_cooling_tube_length, speed);
        }
    }

    if (m_enable_filament_ramming && m_semm) {
        writer.append("; Cooling park\n");
        // let's wait is necessary:
        writer.wait(m_filpar[m_current_tool].delay);
        // we should be at the beginning of the cooling tube again - let's move to parking position:
        const auto _e = -m_cooling_tube_length / 2.f + m_parking_pos_retraction - m_cooling_tube_retraction;
        if (_e != 0.f)
            writer.retract(_e, 2000);
    }

    // Back to the filament's own pressure advance once it is unloaded (a toolchanger's old tool keeps it).
    if (change_pressure && m_filpar[m_current_tool].pressure_advance_enabled &&
        ((do_ramming && !m_is_mk4mmu3) || (cooling_will_happen && m_is_mk4mmu3)))
        writer.disable_linear_advance_value(m_filpar[m_current_tool].pressure_advance);

    if (m_enable_filament_ramming)
        writer.append("; Ramming end\n");

    // this is to align ramming and future wiping extrusions, so the future y-steps can be uniform from the start:
    // the perimeter_width will later be subtracted, it is there to not load while moving over just extruded material
    // Mixed nozzle diameters: the wipe that follows is laid by the incoming tool at its own width.
    const float wipe_pw = m_active_tool_change != nullptr ? tool_line_width(m_active_tool_change->new_tool) :
                          m_local_z_new_tool >= 0         ? tool_line_width(size_t(m_local_z_new_tool)) :
                                                            m_perimeter_width;
    Vec2f pos = Vec2f(end_of_ramming.x(),
        end_of_ramming.y() + (y_step / m_extra_spacing_ramming - wipe_pw) / 2.f + m_perimeter_width);
    if (do_ramming)
        writer.travel(pos, 2400.f);
    else if (m_whole_row_wipe) {
        // Orca #15035: with no ram printed there is no ramming geometry to align with. Start the first
        // wipe row so the purge row lattice continues across the block boundary (the previous box's
        // last row ends at its box top): with the planned depth of whole rows, this box's last row then
        // ends at this box's top and no blank band is left between adjacent purge blocks. The
        // perimeter width is taken off again before the wipe (emit_planned_tool_change()).
        const float wipe_dy         = (is_first_layer() ? m_extra_flow : m_extra_spacing_wipe) * wipe_pw;
        const float wipe_line_width = wipe_pw * m_extra_flow;
        if (m_blocks_active && m_active_tool_change != nullptr)
            // Edge (material blocks): banded boxes keep their beads inside [cursor + pw/2, top + pw/2].
            writer.set_position(Vec2f(end_of_ramming.x(), banded_first_wipe_row_y(*m_active_tool_change, is_first_layer()) +
                                                              m_perimeter_width));
        else
            writer.set_position(Vec2f(end_of_ramming.x(), cleaning_box.ld.y() + m_depth_traversed + wipe_dy -
                                                              (wipe_pw + wipe_line_width) / 2.f + m_perimeter_width));
    } else
        writer.set_position(pos);

    // Sync even on Klipper: [change_filament_gcode] and Tn must not run while the unload is still queued.
    writer.resume_preview().append(flush_planner_queue_command(m_gcode_flavor));
}

// Orca #15144: tower-local X of the heat-up park beside the tower. Nearest x side first, then that
// side pulled back toward the bed edge, then the far side; nullopt (wait in place) if all would leave
// the bed. The rib wall and the stabilization cone bulge past the nominal width rectangle (widest near
// the bottom), and the first-layer brim is printed around the wall later in the layer: the park clears
// the widest of them, so the park point and its drool stay off the tower.
std::optional<float> WipeTower2::wait_for_temp_park_x(const WipeTowerWriter2& writer)
{
    float min_x = 0.f, max_x = m_wipe_tower_width;
    if (m_wall_type == (int) wtwRib) {
        WipeTower::box_coordinates wt_box(Vec2f(0.f, 0.f), m_wipe_tower_width, m_layer_info->depth + m_perimeter_width);
        const BoundingBox rib_bbox = get_extents(generate_rib_polygon(wt_box)); // the fillet stays within this bbox
        min_x = std::min(min_x, unscaled<float>(rib_bbox.min.x()));
        max_x = std::max(max_x, unscaled<float>(rib_bbox.max.x()));
    } else if (m_wall_type == (int) wtwCone) {
        // Same radius and guard as generate_support_cone_wall.
        const double support_scale = get_wipe_tower_cone_base(m_wipe_tower_width, m_wipe_tower_height, m_wipe_tower_depth,
                                                              m_wipe_tower_cone_angle).second;
        const double z = m_sparse_layers_skipped ? (m_current_height + m_layer_info->height) : m_layer_info->z;
        const double r = std::tan(Geometry::deg2rad(m_wipe_tower_cone_angle / 2.f)) * (m_wipe_tower_height - z);
        const double w = m_layer_info->depth + m_perimeter_width;
        if (r > 0.5 * w + 0.01) {
            const float bulge = float(std::sqrt(r * r - 0.25 * w * w) / support_scale);
            min_x = std::min(min_x, m_wipe_tower_width / 2.f - bulge);
            max_x = std::max(max_x, m_wipe_tower_width / 2.f + bulge);
        }
    }
    if (is_first_layer()) {
        // Edge: the brim (an auto -1 is resolved in plan_tower(), Orca #11831); the run-in reserve
        // (#119) widens the first-layer envelope the same way get_brim_width() reports it.
        const float brim = std::max(std::max(0.f, m_wipe_tower_brim_width), m_run_in_reserve);
        min_x -= brim;
        max_x += brim;
    }
    constexpr float gap     = 2.f;
    constexpr float min_gap = 0.5f;
    const bool      on_left = writer.x() < m_wipe_tower_width / 2.f;
    const float     near_x  = on_left ? min_x - gap : max_x + gap;
    const float     far_x   = on_left ? max_x + gap : min_x - gap;
    const float     alpha   = m_wipe_tower_rotation_angle * float(M_PI / 180.);
    // Tower-local -> plate coordinates, as the run-in clamp (interface_before_wipe) and append_tcr2 map them.
    // Orca #15035: writer.rotate() adds the rib offset (set_origin_offset), the same shift the printed wall
    // and the envelope measured above get, so the park keeps clearing the real (shifted) tower.
    auto park_pt_on_bed = [this, &writer, alpha](float side_x) {
        const Vec2f bed_pt = Vec2f(Eigen::Rotation2Df(alpha) * writer.rotate(Vec2f(side_x, writer.y()))) + m_wipe_tower_pos;
        if (!m_bed_polygon.empty() && !m_bed_polygon.contains(Point::new_scale(bed_pt.x(), bed_pt.y())))
            return false;
        // Edge: also stay inside the area every nozzle reaches (extruder_printable_area), as the run-in does.
        if (m_shared_bed.defined &&
            (bed_pt.x() < m_shared_bed.min.x() - EPSILON || bed_pt.x() > m_shared_bed.max.x() + EPSILON ||
             bed_pt.y() < m_shared_bed.min.y() - EPSILON || bed_pt.y() > m_shared_bed.max.y() + EPSILON))
            return false;
        return true;
    };
    if (park_pt_on_bed(near_x))
        return near_x;
    // The ideal near point hangs off the bed: pull it back to the bed edge as long as that still clears
    // the tower envelope by min_gap. Bisection, because with tower rotation and non-rectangular beds the
    // bed edge is not axis-aligned.
    const float limit_x = on_left ? min_x - min_gap : max_x + min_gap;
    if (park_pt_on_bed(limit_x)) {
        float on = limit_x, off = near_x;
        for (int i = 0; i < 8; ++i) {
            const float mid = 0.5f * (on + off);
            if (park_pt_on_bed(mid))
                on = mid;
            else
                off = mid;
        }
        return on;
    }
    if (park_pt_on_bed(far_x))
        return far_x;
    return std::nullopt;
}

// Orca #15144: the blocking wait, tagged. Edge: written for the G-code flavor like the tower interface
// temperatures (RepRapFirmware G10 + M116), where upstream always writes M109.
void WipeTower2::wait_for_temp_on_tower(WipeTowerWriter2& writer, int temperature) const
{
    writer.append(flush_planner_queue_command(m_gcode_flavor));
    writer.append(GCodeWriter::set_temperature(unsigned(temperature), m_gcode_flavor, true, -1, wait_for_temp_tag()));
}

// Change the tool, set a speed override for soluble and flex materials.
void WipeTower2::toolchange_Change(
    WipeTowerWriter2& writer, const size_t new_tool, const std::string& new_material, const int wait_for_temp, const bool wait_beside_tower)
{
    // Ask the writer about how much of the old filament we consumed:
    if (m_current_tool < m_used_filament_length.size())
        m_used_filament_length[m_current_tool] += writer.get_and_reset_used_filament_length();

    // This is where we want to place the custom gcodes. We will use placeholders for this.
    // These will be substituted by the actual gcodes when the gcode is generated.
    // writer.append("[end_filament_gcode]\n");
    // Orca #15441: restore Z to the real topmost printed layer before running change_filament_gcode.
    // The wipe tower can be printing below that height (e.g. wipe_tower_no_sparse_layers), and
    // change_filament_gcode is free to travel anywhere on the bed, so it must not run while the
    // toolhead sits lower than already-printed parts. See append_tcr2() in GCode.cpp.
    writer.append("[restore_layer_z_before_toolchange]\n");
    writer.append("[change_filament_gcode]\n");

    if (m_is_mk4mmu3)
        writer.switch_filament_monitoring(true);

    // Orca #15144: the Tn above was issued without a blocking temperature wait (GCode::set_extruder
    // only raised the target, ahead of the Tn); block here, before the deretraction below, which must
    // not extrude on a cold nozzle. Like the Bambu H2C, park beside the tower for the heat-up so drool
    // lands next to it instead of on its top surface. Raw pre-rotated moves (see the repositioning
    // move below) keep the writer's tracked position at the tower entry.
    const bool wait_for_temp_here = m_wait_for_temp_on_wipe_tower && wait_for_temp > 0;
    if (wait_for_temp_here && wait_beside_tower) {
        if (const std::optional<float> park_x = wait_for_temp_park_x(writer)) {
            const Vec2f stop = writer.rotate(Vec2f(*park_x, writer.y()));
            writer.feedrate(m_travel_speed * 60.f)
                .append(std::string("G1 X") + Slic3r::float_to_string_decimal_point(stop.x()) + " Y" +
                        Slic3r::float_to_string_decimal_point(stop.y()) + never_skip_tag() + "\n");
        }
        wait_for_temp_on_tower(writer, wait_for_temp);
    }

    Vec2f current_pos = writer.pos_rotated();
    writer
        .feedrate(m_travel_speed * 60.f) // see https://github.com/prusa3d/PrusaSlicer/issues/5483
        .append(std::string("G1 X") + Slic3r::float_to_string_decimal_point(current_pos.x()) + " Y" +
            Slic3r::float_to_string_decimal_point(current_pos.y()) + never_skip_tag() + "\n");

    // Orca #15144: no tower to park beside (priming lines, Edge Local-Z reserve slots): wait right here.
    if (wait_for_temp_here && !wait_beside_tower)
        wait_for_temp_on_tower(writer, wait_for_temp);

    writer.append("[deretraction_from_wipe_tower_generator]\n");

    // The toolchange Tn command will be inserted later, only in case that the user does
    // not provide a custom toolchange gcode.
    writer.set_tool(new_tool); // This outputs nothing, the writer just needs to know the tool has changed.
                               // writer.append("[filament_start_gcode]\n");

    writer.flush_planner_queue();
    m_current_tool = new_tool;
}

void WipeTower2::toolchange_Load(WipeTowerWriter2& writer, const WipeTower::box_coordinates& cleaning_box)
{
    if (m_semm && m_enable_filament_ramming && (m_parking_pos_retraction != 0 || m_extra_loading_move != 0)) {
        float xl   = cleaning_box.ld.x() + m_perimeter_width * 0.75f;
        float xr   = cleaning_box.rd.x() - m_perimeter_width * 0.75f;
        float oldx = writer.x(); // the nozzle is in place to do the first wiping moves, we will remember the position

        // Load the filament while moving left / right, so the excess material will not create a blob at a single position.
        float turning_point = (oldx - xl < xr - oldx ? xr : xl);
        float edist         = m_parking_pos_retraction + m_extra_loading_move;

        writer.append("; CP TOOLCHANGE LOAD\n")
            .suppress_preview()
            .load(0.2f * edist, 60.f * m_filpar[m_current_tool].loading_speed_start)
            .load_move_x_advanced(turning_point, 0.7f * edist, m_filpar[m_current_tool].loading_speed) // Fast phase
            .load_move_x_advanced(oldx, 0.1f * edist, 0.1f * m_filpar[m_current_tool].loading_speed)   // Super slow*/

            .travel(oldx, writer.y()) // in case last move was shortened to limit x feedrate
            .resume_preview();

        // Reset the extruder current to the normal value.
        if (m_set_extruder_trimpot)
            writer.set_extruder_trimpot(550);
    }
}

// Wipe the newly loaded filament until the end of the assigned wipe area.
void WipeTower2::toolchange_Wipe(WipeTowerWriter2& writer, const WipeTower::box_coordinates& cleaning_box, float wipe_volume)
{
    // FOrca 0b1f80cd22 (AGPL-3.0): the wipe is laid by the tool that was just loaded (m_current_tool), so
    // it extrudes at that tool's own width and flow, not the tower's structure width. Width and dy move
    // together, and plan_toolchange() reserves the depth with the same width. The box edges stay put.
    const float tool_pw   = tool_line_width(m_current_tool);
    const float tool_flow = tool_extrusion_flow(m_current_tool);

    // Increase flow on first layer, slow down print.
    writer.set_extrusion_flow(tool_flow * (is_first_layer() ? 1.18f : 1.f)).append("; CP TOOLCHANGE WIPE\n");
    const float& xl = cleaning_box.ld.x();
    const float& xr = cleaning_box.rd.x();

    writer.set_extrusion_flow(tool_flow * m_extra_flow);
    const float line_width = tool_pw * m_extra_flow;
    writer.change_analyzer_line_width(line_width);

    // Variables x_to_wipe and traversed_x are here to be able to make sure it always wipes at least
    //   the ordered volume, even if it means violating the box. This can later be removed and simply
    // wipe until the end of the assigned area.

    float x_to_wipe = volume_to_length(wipe_volume, tool_pw, m_layer_height) / m_extra_flow;
    float dy        = (is_first_layer() ? m_extra_flow : m_extra_spacing_wipe) *
               tool_pw; // Don't use the extra spacing for the first layer, but do use the spacing resulting from increased flow.
    // All the calculations in all other places take the spacing into account for all the layers.

    // If spare layers are excluded->if 1 or less toolchange has been done, it must be sill the first layer, too.So slow down.
    const float target_speed = is_first_layer() || (m_num_tool_changes <= 1 && m_sparse_layers_skipped) ?
                                   m_first_layer_speed * 60.f :
                                   std::min(m_wipe_tower_max_purge_speed * 60.f, m_infill_speed * 60.f);
    float       wipe_speed   = 0.33f * target_speed;
    // Edge (material blocks, D5): the first row on a band whose top is another material starts as the first tower
    // layer's first row does: a third of the first-layer speed (capped by this layer's target). The next rows ramp up
    // as on any layer.
    if (m_slow_first_wipe_row)
        wipe_speed = 0.33f * std::min(target_speed, m_first_layer_speed * 60.f);

    // if there is less than 2.5*line_width to the edge, advance straightaway (there is likely a blob anyway)
    if ((m_left_to_right ? xr - writer.x() : writer.x() - xl) < 2.5f * line_width) {
        writer.travel((m_left_to_right ? xr - line_width : xl + line_width), writer.y() + dy);
        m_left_to_right = !m_left_to_right;
    }

    // tool_change(-1) never reaches Wipe (unload-only). Keep the hop at 0 if it ever does:
    // m_active_tool_change is null, and the extra set_layer sits at m_num_layer_changes == m_plan.size().
    // Do not set force_travel on that TCR; finalize decides XY from final_purge_drop / empty gcode.
    size_t tc_idx_in_normal = size_t(-1);
    size_t layer_id         = 0;
    if (m_layer_info != m_plan.end() && m_active_tool_change != nullptr) {
        layer_id                 = size_t(m_layer_info - m_plan.begin());
        const auto &tool_changes = m_layer_info->tool_changes;
        for (size_t i = 0; i < tool_changes.size(); ++i) {
            if (&tool_changes[i] == m_active_tool_change) {
                tc_idx_in_normal = i;
                break;
            }
        }
    }
    // Plan offset still drives the wall-gap skip point (depth / gaps stay put). The hop itself
    // is clamped to the room left in front of the writer: the 2.5-line advance and SEMM load
    // can already have moved Y, and the box is exactly required_depth tall.
    const float plan_stagger = m_active_tool_change == nullptr ?
                                   0.f :
                                   stagger_offset_for(layer_id, *m_active_tool_change, tc_idx_in_normal);
    const float writer_room  = std::max(0.f, cleaning_box.ru.y() - writer.y());
    const float stagger_off  = std::min(plan_stagger, writer_room);
    const float wipe_start_x = writer.x();
    const float wipe_start_y = writer.y();
    const bool  wipe_start_ltr = m_left_to_right;
    if (stagger_off > WT_EPSILON)
        writer.travel(writer.x(), writer.y() + stagger_off);

    auto staggered_ironing_center_x = [this, xl, xr, tc_idx_in_normal, layer_id](float center_x, float area) {
        if (m_perimeter_width <= 0.f || m_active_tool_change == nullptr)
            return center_x;
        // Shared zero-stagger: flag off, first layer, local-Z, interface, final purge.
        if (stagger_offset_for(layer_id, *m_active_tool_change, tc_idx_in_normal) <= 0.f)
            return center_x;

        const size_t slot        = toolchange_entry_stagger_slot(true, layer_id, tc_idx_in_normal);
        const float  x_step      = 0.5f * m_perimeter_width;
        const float  x_offset    = float(int(slot % 9) - 4) * x_step;
        const float  iron_radius = std::ceil(std::sqrt(std::max(0.f, area)) / m_perimeter_width / 2.f) * m_perimeter_width;
        const float  margin      = std::max(1.5f * m_perimeter_width, iron_radius + 0.5f * m_perimeter_width);
        const float  min_x       = xl + margin;
        const float  max_x       = xr - margin;

        if (min_x > max_x)
            return center_x;

        return std::clamp(center_x + x_offset, min_x, max_x);
    };

    float retract_length = m_filpar[m_current_tool].retract_length;
    float retract_speed  = m_filpar[m_current_tool].retract_speed * 60;

    // now the wiping itself:
    for (int i = 0; true; ++i) {
        if (i != 0) {
            if (wipe_speed < 0.34f * target_speed)
                wipe_speed = 0.375f * target_speed;
            else if (wipe_speed < 0.377 * target_speed)
                wipe_speed = 0.458f * target_speed;
            else if (wipe_speed < 0.46f * target_speed)
                wipe_speed = 0.875f * target_speed;
            else
                wipe_speed = std::min(target_speed, wipe_speed + 50.f);
        }

        float traversed_x = writer.x();
        if (i == 0 && !writer.get_is_prime())
        {
            if (m_use_gap_wall) {
                float ironing_length = 3.;
                if (m_left_to_right)
                {
                    float dx = xr - writer.pos().x();
                    if (abs(dx) < ironing_length)
                        ironing_length = abs(dx);
                    writer.extrude(writer.x() + ironing_length, writer.y(), wipe_speed);
                    writer.retract(retract_length, retract_speed);
                    writer.travel(writer.x() - 1.5 * ironing_length, writer.y(), 600.);
                    writer.travel(writer.x() + 0.5f * ironing_length, writer.y(), 240.);
                    const float ironing_center_x = staggered_ironing_center_x(writer.x(), m_filpar[m_current_tool].flat_iron_area);
                    writer.travel(ironing_center_x, writer.y(), 240.);
                    Vec2f pos{writer.x() + 1.f * ironing_length, writer.y()};
                    if (m_stagger_toolchange_start)
                        pos.x() = std::min(pos.x(), xr - 0.5f * m_perimeter_width);
                    writer.spiral_flat_ironing(writer.pos(), m_filpar[m_current_tool].flat_iron_area, m_perimeter_width, flat_iron_speed);
                    writer.travel(pos, wipe_speed);
                    writer.retract(-retract_length, retract_speed);
                    writer.extrude(xr - m_perimeter_width / 2.f, writer.y(), wipe_speed);
                }
                else
                {
                    float dx = xl - writer.pos().x();
                    if (abs(dx) < ironing_length)
                        ironing_length = abs(dx);
                    writer.extrude(writer.x() - ironing_length, writer.y(), wipe_speed);
                    writer.retract(retract_length, retract_speed);
                    writer.travel(writer.x() + 1.5 * ironing_length, writer.y(), 600.);
                    writer.travel(writer.x() - 0.5f * ironing_length, writer.y(), 240.);
                    const float ironing_center_x = staggered_ironing_center_x(writer.x(), m_filpar[m_current_tool].flat_iron_area);
                    writer.travel(ironing_center_x, writer.y(), 240.);
                    Vec2f pos{writer.x() - 1.0f * ironing_length, writer.y()};
                    if (m_stagger_toolchange_start)
                        pos.x() = std::max(pos.x(), xl + 0.5f * m_perimeter_width);
                    writer.spiral_flat_ironing(writer.pos(), m_filpar[m_current_tool].flat_iron_area, m_perimeter_width, flat_iron_speed);
                    writer.travel(pos, wipe_speed);
                    writer.retract(-retract_length, retract_speed);
                    writer.extrude(xl + m_perimeter_width / 2.f, writer.y(), wipe_speed);
                }
            } else {
                if (m_left_to_right)
                    writer.extrude(xr - m_perimeter_width / 2.f, writer.y(), wipe_speed);
                else
                    writer.extrude(xl + m_perimeter_width / 2.f, writer.y(), wipe_speed);
            }
        }
        else
        {
            if (m_left_to_right)
                writer.extrude(xr - m_perimeter_width / 2.f, writer.y(), wipe_speed);
            else
                writer.extrude(xl + m_perimeter_width / 2.f, writer.y(), wipe_speed);
        }

        if (writer.y() + float(EPSILON) > cleaning_box.lu.y() - 0.5f * line_width)
            break; // in case next line would not fit

        traversed_x -= writer.x();
        x_to_wipe -= std::abs(traversed_x);
        // Orca #15035: with no ram printed the box was planned as whole wipe rows; fill it completely
        // (the purge is rounded up to the planned rows) so the next block starts right above it.
        if (!m_whole_row_wipe && x_to_wipe < WT_EPSILON) {
            break;
        }
        // stepping to the next line:
        writer.extrude(writer.x(), writer.y() + dy);
        m_left_to_right = !m_left_to_right;
    }

    // Wrap-around: the hop leaves a strip between the original wipe start and the staggered
    // Y. The box is sized exactly to required_depth, so stopping at the top would drop that
    // volume and leave an empty band for the next layer. Travel back to the unstaggered
    // start and spend the rest of x_to_wipe there. Tower depth and gap positions stay put.
    // Orca #15035: a whole-row box is filled completely, the strip below the staggered start as well.
    if (stagger_off > WT_EPSILON && (x_to_wipe > WT_EPSILON || m_whole_row_wipe)) {
        writer.travel(wipe_start_x, wipe_start_y);
        m_left_to_right      = wipe_start_ltr;
        const float wrap_top = wipe_start_y + stagger_off;
        for (;;) {
            if (writer.y() + float(EPSILON) >= wrap_top)
                break;
            float traversed_x = writer.x();
            if (m_left_to_right)
                writer.extrude(xr - m_perimeter_width / 2.f, writer.y(), wipe_speed);
            else
                writer.extrude(xl + m_perimeter_width / 2.f, writer.y(), wipe_speed);
            traversed_x -= writer.x();
            x_to_wipe -= std::abs(traversed_x);
            if (!m_whole_row_wipe && x_to_wipe < WT_EPSILON)
                break;
            if (writer.y() + dy + float(EPSILON) >= wrap_top)
                break;
            writer.extrude(writer.x(), writer.y() + dy);
            m_left_to_right = !m_left_to_right;
        }
    }

    // We may be going back to the model - wipe the nozzle. If this is followed
    // by finish_layer, this wipe path will be overwritten.
    writer.add_wipe_point(writer.x(), writer.y())
          .add_wipe_point(writer.x(), writer.y() - dy)
          .add_wipe_point(! m_left_to_right ? m_wipe_tower_width : 0.f, writer.y() - dy);

    if (m_layer_info != m_plan.end()) {
        size_t final_tool_on_layer = m_current_tool;
        if (!m_layer_info->tool_changes.empty())
            final_tool_on_layer = m_layer_info->tool_changes.back().new_tool;
        else if (!m_layer_info->local_z_tool_changes.empty())
            final_tool_on_layer = m_layer_info->local_z_tool_changes.back().new_tool;

        if (m_current_tool != final_tool_on_layer)
            m_left_to_right = !m_left_to_right;
    }

    writer.set_extrusion_flow(m_extrusion_flow); // Reset the extrusion flow.
    writer.change_analyzer_line_width(m_perimeter_width);
}

WipeTower::ToolChangeResult WipeTower2::finish_layer() { return finish_layer_impl(nullptr, true); }

WipeTower::ToolChangeResult WipeTower2::finish_layer_bands(const std::vector<BandFill> &fills, bool with_shell)
{
    return finish_layer_impl(&fills, with_shell);
}

// The inner perimeter and the grid of one region: today's single sparse region above the tool changes, or one
// band's leftover on a banded tower.
void WipeTower2::fill_region(WipeTowerWriter2 &writer, const WipeTower::box_coordinates &fill_box, float feedrate, bool first_layer,
                             bool solid_infill)
{
    // inner perimeter of the sparse section, if there is space for it:
    if (fill_box.ru.y() - fill_box.rd.y() > m_perimeter_width - WT_EPSILON)
        writer.rectangle(fill_box.ld, fill_box.rd.x() - fill_box.ld.x(), fill_box.ru.y() - fill_box.rd.y(), feedrate);

    // we are in one of the corners, travel to ld along the perimeter:
    if (writer.x() > fill_box.ld.x() + EPSILON)
        writer.travel(fill_box.ld.x(), writer.y());
    if (writer.y() > fill_box.ld.y() + EPSILON)
        writer.travel(writer.x(), fill_box.ld.y());

    // Extrude infill to support the material to be printed above.
    const float dy    = (fill_box.lu.y() - fill_box.ld.y() - m_perimeter_width);
    float       left  = fill_box.lu.x() + 2 * m_perimeter_width;
    float       right = fill_box.ru.x() - 2 * m_perimeter_width;
    if (dy > m_perimeter_width) {
        writer.travel(fill_box.ld + Vec2f(m_perimeter_width * 2, 0.f))
            .append(";--------------------\n"
                    "; CP EMPTY GRID START\n")
            .comment_with_value(" layer #", m_num_layer_changes + 1);

        if (solid_infill) {
            float sparse_factor = 1.5f; // 1=solid, 2=every other line, etc.
            if (first_layer) {          // the infill should touch perimeters
                left -= m_perimeter_width;
                right += m_perimeter_width;
                sparse_factor = 1.f;
            }
            float y       = fill_box.ld.y() + m_perimeter_width;
            int   n       = dy / (m_perimeter_width * sparse_factor);
            float spacing = (dy - m_perimeter_width) / (n - 1);
            int   i       = 0;
            for (i = 0; i < n; ++i) {
                writer.extrude(writer.x(), y, feedrate).extrude(i % 2 ? left : right, y);
                y = y + spacing;
            }
            writer.extrude(writer.x(), fill_box.lu.y());
        } else {
            // Extrude an inverse U at the left of the region and the sparse infill.
            writer.extrude(fill_box.lu + Vec2f(m_perimeter_width * 2, 0.f), feedrate);

            const int   n  = 1 + int((right - left) / m_bridging);
            const float dx = (right - left) / n;
            for (int i = 1; i <= n; ++i) {
                float x = left + dx * i;
                writer.travel(x, writer.y());
                writer.extrude(x, i % 2 ? fill_box.rd.y() : fill_box.ru.y());
            }
        }

        writer.append("; CP EMPTY GRID END\n"
                      ";------------------\n\n\n\n\n\n\n");
    }
}

WipeTower::ToolChangeResult WipeTower2::finish_layer_impl(const std::vector<BandFill> *band_fills, bool with_shell)
{
    assert(!with_shell || !this->layer_finished());
    if (with_shell)
        m_current_layer_finished = true;

    size_t old_tool = m_current_tool;

    WipeTowerWriter2 writer(m_layer_height, m_perimeter_width, m_gcode_flavor, m_filpar, m_enable_arc_fitting, m_printer_model);
    writer.set_origin_offset(m_rib_offset) // Orca #15035
        .set_extrusion_flow(m_extrusion_flow)
        .set_z(m_z_pos)
        .set_initial_tool(m_current_tool)
        .set_y_shift(m_y_shift - (m_current_shape == SHAPE_REVERSED ? m_layer_info->toolchanges_depth() : 0.f));

    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n");

    // Slow down on the 1st layer.
    // If spare layers are excluded -> if 1 or less toolchange has been done, it must be still the first layer, too. So slow down.
    bool  first_layer   = is_first_layer() || (m_num_tool_changes <= 1 && m_sparse_layers_skipped);
    float feedrate      = first_layer ? m_first_layer_speed * 60.f : std::min(m_wipe_tower_max_purge_speed * 60.f, m_infill_speed * 60.f);
    // Edge: what this visit lays is printed, not purged, so the filament's max print speed holds it.
    const auto print_feedrate = [this](float f) { return m_filpar[m_current_tool].cap_print_feedrate(f); };
    feedrate            = print_feedrate(feedrate);
    bool  toolchanges_on_layer = m_layer_info->toolchanges_depth() > WT_EPSILON;
    // Edge (consistent layer time PR 5): a time tower layer above the first prints its wall and loops, no sparse grid.
    const bool time_tower_layer = m_time_tower && band_fills == nullptr && with_shell && !first_layer && !toolchanges_on_layer &&
                                  m_layer_info->tool_changes.empty() && m_layer_info->local_z_tool_changes.empty() &&
                                  m_layer_info->local_z_reserve_slot_count == 0 && !m_layer_info->combined_away;
    if (band_fills == nullptr) {
        float reserve_depth = m_layer_info->local_z_reserve_depth();
        float current_depth = std::max(0.f, m_layer_info->depth - m_layer_info->toolchanges_depth() - reserve_depth);
        float fill_depth    = std::max(0.f, current_depth - m_perimeter_width);
        WipeTower::box_coordinates fill_box(Vec2f(m_perimeter_width, m_layer_info->depth - fill_depth),
                                            m_wipe_tower_width - 2 * m_perimeter_width, fill_depth);

        writer.set_initial_position((m_left_to_right ? fill_box.ru : fill_box.lu), // so there is never a diagonal travel
                                    m_wipe_tower_width, m_wipe_tower_depth, m_internal_rotation);

        // Is there a soluble filament wiped/rammed at the next layer?
        // If so, the infill should not be sparse.
        bool solid_infill = m_layer_info + 1 == m_plan.end() ? false : layer_has_soluble_toolchange(*(m_layer_info + 1));
        solid_infill |= first_layer && m_adhesion;

        if (! time_tower_layer)
            fill_region(writer, fill_box, feedrate, first_layer, solid_infill);
    } else {
        // Edge (material blocks): each band's leftover the caller picked for this filament, in turn.
        const WipeTower::box_coordinates *first_box = band_fills->empty() ? nullptr : &band_fills->front().box;
        writer.set_initial_position(first_box != nullptr ? (m_left_to_right ? first_box->ru : first_box->lu) :
                                                           Vec2f(m_perimeter_width, m_perimeter_width),
                                    m_wipe_tower_width, m_wipe_tower_depth, m_internal_rotation);
        for (const BandFill &fill : *band_fills) {
            // To the nearer top corner of the band first, along the band edge: the tower is crossed at the
            // band's own height, never diagonally.
            const Vec2f corner = std::abs(writer.x() - fill.box.lu.x()) < std::abs(writer.x() - fill.box.ru.x()) ? fill.box.lu : fill.box.ru;
            writer.travel(writer.x(), corner.y()).travel(corner);
            fill_region(writer, fill.box, feedrate, first_layer, fill.solid);
        }
    }

    if (!with_shell) {
        // Edge (material blocks): band fills only. The wall, the brim and the layer's height come with the
        // layer's shell filament.
        writer.add_wipe_point(writer.pos());
        writer.add_wipe_point(Vec2f(writer.x() < m_wipe_tower_width / 2.f ? writer.x() + 2.f * m_perimeter_width :
                                                                            writer.x() - 2.f * m_perimeter_width,
                                    writer.y()));
        writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n");
        if (m_current_tool < m_used_filament_length.size())
            m_used_filament_length[m_current_tool] += writer.get_and_reset_used_filament_length();
        return construct_tcr(writer, false, old_tool, true);
    }

    const float spacing = m_perimeter_width - m_layer_height * float(1. - M_PI_4);
    feedrate = print_feedrate(first_layer ? m_first_layer_speed * 60.f :
                                            std::min(m_wipe_tower_max_purge_speed * 60.f, m_perimeter_speed * 60.f));

    // Edge (consistent layer time PR 5): the time tower's loops, inside the wall (a cone tower: inside its rectangle,
    // which keeps one shape on every layer while the cone shrinks). The last loop of the visit conditions the nozzle at
    // the part's outer-wall flow rate; every loop before it, and the wall, are paced. With no loop that fits, the wall is
    // that last loop. The writer caps every speed at the filament's maximum volumetric speed.
    Polygons time_loops;
    float    wall_feedrate = feedrate;
    float    conditioning  = feedrate;
    bool     wall_paced    = false;
    if (time_tower_layer) {
        const WipeTower::box_coordinates loop_box(Vec2f(0.f, 0.f), m_wipe_tower_width, m_layer_info->depth + m_perimeter_width);
        time_loops = time_tower_loops(m_wall_type == (int) wtwCone ? generate_rectange_polygon(loop_box.ld, loop_box.ru) :
                                                                     support_rib_wall_polygon(loop_box, m_wall_type == (int) wtwRib));
        const float mm3_per_mm = m_extrusion_flow * filament_area();
        const float rate       = time_tower_conditioning_rate();
        conditioning           = print_feedrate(rate > 0.f && mm3_per_mm > 0.f ? std::max(60.f, 60.f * rate / mm3_per_mm) : feedrate);
        wall_paced             = ! time_loops.empty();
        if (wall_paced)
            writer.append(std::string(CLT_PACE_START_TAG) + "\n").force_feedrate_once();
        else
            wall_feedrate = conditioning;
    }

    Polygon poly;
    if (m_wall_type == (int) wtwCone) {
        WipeTower::box_coordinates wt_box(Vec2f(0.f, (m_current_shape == SHAPE_REVERSED ? m_layer_info->toolchanges_depth() : 0.f)),
                                          m_wipe_tower_width, m_layer_info->depth + m_perimeter_width);
        // outer contour (always)
        bool infill_cone = first_layer && m_wipe_tower_width > 2 * spacing && m_wipe_tower_depth > 2 * spacing;
        std::vector<Vec2f> skip_points = get_wall_skip_points(m_layer_info - m_plan.begin());
        poly = generate_support_cone_wall(writer, wt_box, wall_feedrate, infill_cone, spacing, skip_points, interface_gaps_of_layer());
    } else {
        WipeTower::box_coordinates wt_box(Vec2f(0.f, 0.f), m_wipe_tower_width, m_layer_info->depth + m_perimeter_width);
        std::vector<Vec2f> skip_points = get_wall_skip_points(m_layer_info - m_plan.begin());
        poly = generate_support_rib_wall(writer, wt_box, wall_feedrate, first_layer, m_wall_type == (int) wtwRib, true, skip_points,
                                         interface_gaps_of_layer());
    }
    if (wall_paced)
        writer.append(std::string(CLT_PACE_END_TAG) + "\n").force_feedrate_once();

    // The plan's z, also with no sparse layers: the nozzle comes down to the lower tower from there, so that nothing may
    // stand in the tower's way up to it.
    const auto record_printed_wall = [this, &writer, laid = plan_layer_laid(size_t(m_layer_info - m_plan.begin()))](const Polygon &loop) {
        if (! laid)
            return;
        Polyline printed = to_polyline(loop);
        for (Point &p : printed.points)
            p = Point::new_scale(writer.rotate(unscaled<float>(p)));
        m_printed_wall[m_z_pos].push_back(std::move(printed));
    };
    record_printed_wall(poly);

    // brim with chamfer (gradual layer-by-layer reduction)
    int loops_num = (m_wipe_tower_brim_width + spacing / 2.f) / spacing;

    // Apply brim logic based on chamfer setting
    if (m_wipe_tower_brim_width > 0) {
        if (first_layer) {
            // First layer: always print full brim (loops_num unchanged)
        } else if (m_prime_tower_brim_chamfer) {
            // Non-first layer + chamfer enabled: apply gradual reduction
            // Calculate distance from first layer with tool changes
            size_t current_idx = m_layer_info - m_plan.begin();
            // Edge (OD16 review): in printed layers, so a combined tower steps one loop per printed layer.
            // With sparse layers skipped G-code leaves out every layer but the first and those with a tool
            // change (WipeTowerIntegration::tool_change), so count only those.
            int    dist_to_1st = wipe_tower_printed_layer_distance(m_plan, m_first_layer_idx, current_idx, [this](size_t idx) {
                return ! m_sparse_layers_skipped || idx == m_first_layer_idx || ! m_plan[idx].tool_changes.empty();
            });

            // Validate m_first_layer_idx to prevent invalid index access
            // A layer below the first one with tool changes has no chamfer either: a negative
            // distance would add a brim loop per layer down (see WipeTower::finish_layer).
            if (m_first_layer_idx == size_t(-1) || m_first_layer_idx >= m_plan.size() || dist_to_1st < 0) {
                // Invalid first layer index, don't print brim
                loops_num = 0;
            } else {
            // Stop print chamfer if depth changes
            bool depth_changed = (m_layer_info->depth != m_plan[m_first_layer_idx].depth);
            if (depth_changed) {
                loops_num = 0;
            } else {
                // Limit max chamfer width to configured value
                int chamfer_loops_num = (int) (m_prime_tower_brim_chamfer_max_width / spacing);
                loops_num             = std::min(loops_num, chamfer_loops_num) - dist_to_1st;
                // Ensure loops_num doesn't go negative
                if (loops_num < 0)
                    loops_num = 0;
            }
        }
        } else {
            // Non-first layer + chamfer disabled: don't print brim (revert to original behavior)
            loops_num = 0;
        }
    }

    if (loops_num > 0) {
        writer.append("; WIPE_TOWER_BRIM_START\n");

        // A tower interface run-in also crosses the brim loops (the chamfer above the first layer).
        const std::vector<TowerInterface::GapPoint> loop_gaps = interface_gaps_of_layer();
        for (int i = 0; i < loops_num; ++i) {
            poly   = offset(poly, scale_(spacing)).front();
            record_printed_wall(poly);
            // Edge (OD16 review): a layer folded into a later one prints nothing, so the conflict checker
            // and the object brim must not see a wall at its z.
            if (! m_layer_info->combined_away) {
                m_outer_wall[m_z_pos].push_back(to_polyline(poly));
                // Orca #15035: the brim and conflict checks read it at the tower position, like the G-code.
                m_outer_wall[m_z_pos].back().translate(Point::new_scale(m_rib_offset.x(), m_rib_offset.y()));
            }
            if (! loop_gaps.empty()) {
                Polygon   inserted;
                Polylines pieces = TowerInterface::cut_wall_gaps(poly, loop_gaps, 2.5f * m_perimeter_width, inserted);
                writer.generate_path(pieces, feedrate, m_filpar[m_current_tool].retract_length, m_filpar[m_current_tool].retract_speed * 60,
                                     m_used_fillet);
                continue;
            }
            int cp = poly.closest_point_index(Point::new_scale(writer.x(), writer.y()));
            writer.travel(unscale(poly.points[cp]).cast<float>());
            for (int j = cp + 1; true; ++j) {
                if (j == int(poly.points.size()))
                    j = 0;
                writer.extrude(unscale(poly.points[j]).cast<float>());
                if (j == cp)
                    break;
            }
        }

        writer.append("; WIPE_TOWER_BRIM_END\n");

        // Save actual brim width only on first layer
        if (first_layer) {
            m_wipe_tower_brim_width_real = loops_num * spacing;
        }
    }

    // `poly` is the outermost line of the layer by now.
    if (m_bed_outline.empty() && plan_layer_laid(size_t(m_layer_info - m_plan.begin()))) {
        m_bed_outline = to_polyline(poly);
        m_bed_outline.translate(Point::new_scale(m_rib_offset.x(), m_rib_offset.y()));
    }

    // Edge (consistent layer time PR 5): the time tower's loops, after the wall (and any chamfer brim loop): the paced
    // ones, then the conditioning loop, last in the visit. The wipe then follows the conditioning loop.
    if (! time_loops.empty()) {
        const float retract_length = m_filpar[m_current_tool].retract_length;
        const float retract_speed  = m_filpar[m_current_tool].retract_speed * 60;
        if (time_loops.size() > 1) {
            writer.append(std::string(CLT_PACE_START_TAG) + "\n").force_feedrate_once();
            for (size_t i = 0; i + 1 < time_loops.size(); ++i) {
                Polylines loop{ to_polyline(time_loops[i]) };
                writer.generate_path(loop, feedrate, retract_length, retract_speed, m_used_fillet);
            }
            writer.append(std::string(CLT_PACE_END_TAG) + "\n").force_feedrate_once();
        }
        writer.append(";CLT_CONDITIONING_LOOP\n");
        Polylines last{ to_polyline(time_loops.back()) };
        writer.generate_path(last, conditioning, retract_length, retract_speed, m_used_fillet);
        poly = time_loops.back();
    }

    // Now prepare future wipe.
    int i = poly.closest_point_index(Point::new_scale(writer.x(), writer.y()));
    writer.add_wipe_point(writer.pos());
    writer.add_wipe_point(unscale(poly.points[i == 0 ? int(poly.points.size()) - 1 : i - 1]).cast<float>());

    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n");

    // Ask our writer about how much material was consumed.
    // Skip this in case the layer is sparse and config option to not print sparse layers is enabled.
    // Orca #15841: a folded layer prints nothing, so it consumes nothing and adds no height of its own.
    const bool combined_away = m_layer_info != m_plan.end() && m_layer_info->combined_away;
    if ((!m_sparse_layers_skipped || toolchanges_on_layer || first_layer) && !combined_away) {
        if (m_current_tool < m_used_filament_length.size())
            m_used_filament_length[m_current_tool] += writer.get_and_reset_used_filament_length();
        m_current_height += m_layer_info->height;
    }

    return construct_tcr(writer, false, old_tool, true);
}

// Static method to get the radius and x-scaling of the stabilizing cone base.
std::pair<double, double> WipeTower2::get_wipe_tower_cone_base(double width, double height, double depth, double angle_deg)
{
    double R             = std::tan(Geometry::deg2rad(angle_deg / 2.)) * height;
    double fake_width    = 0.66 * width;
    double diag          = std::hypot(fake_width / 2., depth / 2.);
    double support_scale = 1.;
    if (R > diag) {
        double w      = fake_width;
        double sin    = 0.5 * depth / diag;
        double tan    = depth / w;
        double t      = (R - diag) * sin;
        support_scale = (w / 2. + t / tan + t * tan) / (w / 2.);
    }
    return std::make_pair(R, support_scale);
}

Polygon WipeTower2::cone_base_polygon(double width, double depth, double height, double angle_deg)
{
    Polygon box({Point::new_scale(Vec2d(0., 0.)), Point::new_scale(Vec2d(width, 0.)),
                 Point::new_scale(Vec2d(width, depth)), Point::new_scale(Vec2d(0., depth))});
    if (angle_deg <= EPSILON || height <= EPSILON || width <= EPSILON || depth <= EPSILON)
        return box;
    const auto [R, x_scale] = get_wipe_tower_cone_base(width, height, depth, angle_deg);
    if (R <= EPSILON)
        return box;
    const Vec2d center(width / 2., depth / 2.);
    Polygon ellipse;
    for (double alpha = 0.; alpha < 2. * M_PI; alpha += M_PI / 20.)
        ellipse.points.push_back(Point::new_scale(center + R * Vec2d(std::cos(alpha) / x_scale, std::sin(alpha))));
    Polygons u = union_({box, ellipse});
    return u.empty() ? box : u.front();
}

// Static method to extract wipe_volumes[from][to] from the configuration.
std::vector<std::vector<float>> WipeTower2::extract_wipe_volumes(const PrintConfig& config)
{
    // Get wiping matrix to get number of extruders and convert vector<double> to vector<float>:
    std::vector<float> wiping_matrix(cast<float>(config.flush_volumes_matrix.values));
    auto               scale = config.flush_multiplier;

    // The values shall only be used when SEMM is enabled. The purging for other printers
    // is determined by filament_minimal_purge_on_wipe_tower.
    if (!config.purge_in_prime_tower.value || !config.single_extruder_multi_material.value)
        std::fill(wiping_matrix.begin(), wiping_matrix.end(), 0.f);

    // Extract purging volumes for each extruder pair:
    std::vector<std::vector<float>> wipe_volumes;
    unsigned int                    number_of_extruders = (unsigned int) (sqrt(wiping_matrix.size()) + EPSILON);
    if (flush_matrix_layout(wiping_matrix.size(), config.nozzle_diameter.size()).per_nozzle()) {
        // One matrix per nozzle (Bambu Studio's 2 x N x N): the block of the nozzle the new filament prints from.
        wipe_volumes = flush_matrix_for_changes(config.flush_volumes_matrix.values, config.nozzle_diameter.size(), config.filament_map.values);
        number_of_extruders = (unsigned int) wipe_volumes.size();
        if (!config.purge_in_prime_tower.value || !config.single_extruder_multi_material.value)
            for (std::vector<float> &row : wipe_volumes)
                std::fill(row.begin(), row.end(), 0.f);
    } else {
        for (size_t i = 0; i < number_of_extruders; ++i)
            wipe_volumes.push_back(
                std::vector<float>(wiping_matrix.begin() + i * number_of_extruders, wiping_matrix.begin() + (i + 1) * number_of_extruders));
    }

    // Also include filament_minimal_purge_on_wipe_tower. This is needed for the preview.
    for (unsigned int i = 0; i < number_of_extruders; ++i)
        for (unsigned int j = 0; j < number_of_extruders; ++j)
            wipe_volumes[i][j] = std::max<float>(
                wipe_volumes[i][j] * scale,
                get_value_at(config, config.filament_minimal_purge_on_wipe_tower, ConfigFlowDomain::Filament, j));

    // Ultra (Phase 7, tower geometry half): a change between filaments on DIFFERENT physical nozzles is a
    // nozzle switch, not a color purge (the gcode-side gate at GCode.cpp already emits zero flush for it).
    // Zero those pairs here too so the prime tower is not SIZED for purges that never happen. Same predicate
    // as the emit-time gate; guarded on filament_map so classic single-nozzle towers are unchanged.
    const std::vector<int>& fm = config.filament_map.values;
    if (!fm.empty()) {
        for (unsigned int i = 0; i < number_of_extruders; ++i)
            for (unsigned int j = 0; j < number_of_extruders; ++j)
                if (i < fm.size() && j < fm.size() && fm[i] != fm[j])
                    wipe_volumes[i][j] = 0.f;
    }

    return wipe_volumes;
}

// Orca #15149: on a multi-nozzle printer flush_volumes_matrix can hold one filaments x filaments block per
// nozzle (ToolOrdering's prepare_flush_matrices reads it that way). Read as one square it gives a matrix of the
// wrong shape. One tower serves every nozzle and the filament-to-nozzle assignment is only decided later by
// ToolOrdering, so fold the blocks with std::max: the depth reserved has to cover the worst nozzle.
// Edge: the block size comes from the filament count, not from sqrt(size / nozzles) as upstream does - Edge's
// PresetBundle writes a single block whatever the nozzle count, and on a four-toolhead U1 with two filaments
// that single 2 x 2 block would read as four 1 x 1 blocks. Anything that is neither one block nor one per
// nozzle is returned as it is, as before.
std::vector<float> WipeTower2::fold_flush_volumes_matrix(const ConfigBase &config, const std::vector<double> &raw)
{
    const auto  *nozzles   = dynamic_cast<const ConfigOptionFloats *>(config.option("nozzle_diameter"));
    const auto  *colours   = dynamic_cast<const ConfigOptionStrings *>(config.option("filament_colour"));
    const size_t nozzle_nums = (nozzles == nullptr || nozzles->values.empty()) ? 1 : nozzles->values.size();
    const size_t filaments   = colours == nullptr ? 0 : colours->values.size();
    const size_t block       = filaments * filaments;
    if (nozzle_nums < 2 || block == 0 || raw.size() != block * nozzle_nums)
        return cast<float>(raw);
    std::vector<float> folded(block, 0.f);
    for (size_t nozzle_id = 0; nozzle_id < nozzle_nums; ++nozzle_id) {
        const std::vector<double> part = get_flush_volumes_matrix(raw, nozzle_id, nozzle_nums);
        for (size_t k = 0; k < block; ++k)
            folded[k] = std::max(folded[k], float(part[k]));
    }
    return folded;
}

float WipeTower2::estimate_semm_flush_volume(const ConfigBase& config, size_t filaments_cnt)
{
    const auto *matrix_opt = dynamic_cast<const ConfigOptionFloats *>(config.option("flush_volumes_matrix"));
    if (matrix_opt == nullptr || matrix_opt->values.empty())
        return 0.f;

    std::vector<float> wiping_matrix = fold_flush_volumes_matrix(config, matrix_opt->values);
    float              scale = 1.f;
    if (const auto *mult = dynamic_cast<const ConfigOptionFloats *>(config.option("flush_multiplier"));
        mult != nullptr && !mult->values.empty())
        scale = float(mult->get_at(0));
    else if (const auto *mult_f = dynamic_cast<const ConfigOptionFloat *>(config.option("flush_multiplier")))
        scale = float(mult_f->value);

    const bool purge_in_tower = config.option("purge_in_prime_tower") != nullptr && config.option("purge_in_prime_tower")->getBool();
    const bool semm           = config.option("single_extruder_multi_material") != nullptr &&
                      config.option("single_extruder_multi_material")->getBool();
    if (!purge_in_tower || !semm)
        std::fill(wiping_matrix.begin(), wiping_matrix.end(), 0.f);

    const unsigned int number_of_extruders = (unsigned int) (sqrt(wiping_matrix.size()) + EPSILON);
    if (number_of_extruders == 0)
        return 0.f;

    std::vector<std::vector<float>> wipe_volumes;
    for (size_t i = 0; i < number_of_extruders; ++i)
        wipe_volumes.push_back(
            std::vector<float>(wiping_matrix.begin() + i * number_of_extruders, wiping_matrix.begin() + (i + 1) * number_of_extruders));

    const auto *minimal_purge = dynamic_cast<const ConfigOptionFloats *>(config.option("filament_minimal_purge_on_wipe_tower"));
    for (unsigned int i = 0; i < number_of_extruders; ++i)
        for (unsigned int j = 0; j < number_of_extruders; ++j) {
            wipe_volumes[i][j] *= scale;
            if (minimal_purge != nullptr)
                wipe_volumes[i][j] = std::max<float>(
                    wipe_volumes[i][j], float(get_value_at(config, *minimal_purge, ConfigFlowDomain::Filament, j)));
        }

    float maximum = 0.f;
    for (const std::vector<float> &v : wipe_volumes)
        maximum += *std::max_element(v.begin(), v.end());
    maximum = maximum * filaments_cnt / wipe_volumes.size();

    // Orca: it's overshooting a bit, so let's reduce it a bit
    maximum *= 0.6f;
    return maximum;
}

static float get_wipe_depth(float volume, float layer_height, float perimeter_width, float extra_flow, float extra_spacing, float width)
{
    float length_to_extrude = (volume_to_length(volume, perimeter_width, layer_height)) / extra_flow;
    length_to_extrude       = std::max(length_to_extrude, 0.f);

    return (int(length_to_extrude / width) + 1) * perimeter_width * extra_spacing;
}

WipeTower2::ChangeDepth WipeTower2::plan_change_depth(const ChangeRows &rows, float width, float layer_height)
{
    ChangeDepth out;
    float length_to_extrude = volume_to_length(rows.ramming_volume, rows.ramming_line_width, layer_height);
    float num_lines         = rows.has_ramming ? std::max(1.0f, std::ceil(length_to_extrude / width)) : 0.f;
    out.ramming_depth       = num_lines * rows.ramming_line_width * rows.ramming_step * rows.ramming_spacing;
    // Orca #15035: the first wipe line rides on the last (partly used) ramming row; without a ram that
    // row does not exist, so the whole wipe volume needs reserved wiping depth.
    out.first_wipe_line     = rows.has_ramming ? -(width * ((length_to_extrude / width) - int(length_to_extrude / width)) - width) : 0.f;

    float first_wipe_volume = length_to_volume(out.first_wipe_line, rows.wipe_line_width * rows.extra_flow, layer_height);
    out.wiping_depth        = get_wipe_depth(rows.wipe_volume - first_wipe_volume, layer_height, rows.wipe_line_width, rows.extra_flow,
                                             rows.wipe_spacing, width);
    return out;
}

Vec2f WipeTower2::estimate_footprint(const FootprintInput &in)
{
    const size_t n = in.filaments.size();
    if (n < 2 || in.changes == 0 || in.layer_height < EPSILON)
        return Vec2f::Zero();

    // m_wipe_tower_depth at a body width: the deepest layer plus one structure line, as plan_tower() makes it. Every
    // layer plans whole rows; the first one at its own height and spacing (wipe_planning_spacing()).
    const float first_height = in.first_layer_height > EPSILON ? in.first_layer_height : in.layer_height;
    bool        fits         = true;
    auto tower_depth = [&in, n, first_height, &fits](float width) {
        float deepest = 0.f;
        for (const bool first_layer : { true, false }) {
            // The change into each filament, from the filament that makes it deepest.
            std::vector<float> depths(n, 0.f);
            for (size_t to = 0; to < n; ++to)
                for (size_t from = 0; from < n; ++from) {
                    if (from == to)
                        continue;
                    ChangeRows rows;
                    rows.ramming_line_width = in.filaments[from].ramming_line_width;
                    rows.ramming_volume     = in.filaments[from].ramming_volume;
                    rows.ramming_step       = in.filaments[from].ramming_step;
                    rows.ramming_spacing    = in.ramming_spacing;
                    rows.has_ramming        = in.filaments[from].has_ramming;
                    rows.wipe_line_width    = in.filaments[to].line_width;
                    rows.extra_flow         = in.extra_flow;
                    rows.wipe_spacing       = first_layer ? in.extra_flow : in.wipe_spacing;
                    rows.wipe_volume        = in.filaments[to].wipe_volume;
                    const float row_width   = width - in.structure_width - 2 * rows.ramming_line_width;
                    if (row_width <= float(EPSILON)) {
                        fits = false;
                        return 0.f;
                    }
                    const ChangeDepth change = plan_change_depth(rows, row_width, first_layer ? first_height : in.layer_height);
                    depths[to] = std::max(depths[to], change.ramming_depth + change.wiping_depth);
                }
            // A layer with fewer changes than filaments leaves the shallowest out at worst.
            std::sort(depths.begin(), depths.end(), std::greater<float>());
            float layer_depth = 0.f;
            if (in.changes_factor > 1.)
                layer_depth = float(double(depths.front()) * double(in.changes) * in.changes_factor);
            else
                for (size_t i = 0; i < std::min(in.changes, n); ++i)
                    layer_depth += depths[i];
            deepest = std::max(deepest, layer_depth);
        }
        return deepest + in.structure_width;
    };

    float width = in.width;
    float depth = tower_depth(width);
    if (!fits)
        return Vec2f::Zero();
    if (!in.rib_wall)
        return Vec2f(width, depth);

    // generate(): the body squared, its rows planned again at that width, then the ribs.
    width = align_ceil(std::sqrt(std::fabs(depth * width)), in.structure_width);
    depth = tower_depth(width);
    if (!fits)
        return Vec2f::Zero();
    RibShape shape;
    shape.width      = width;
    shape.depth      = depth;
    shape.rib_length = planned_rib_length(width, depth, in.height, in.extra_rib_length, true);
    shape.rib_width  = std::min(in.rib_width, std::min(depth, width) / 2.f);
    shape.fillet     = in.fillet;
    // The first layer's ribs are a little shorter (by its z over the tower height, which is known only after slicing).
    shape.z          = 0.f;
    shape.height     = 1.f;
    return unscaled<float>(get_extents(wall_polygon(shape, WipeTower::box_coordinates(Vec2f(0.f, 0.f), width, depth), true)).size());
}

// Appends a toolchange into m_plan and calculates neccessary depth of the corresponding box
void WipeTower2::plan_toolchange(float z_par, float layer_height_par, unsigned int old_tool, unsigned int new_tool, float wipe_volume)
{
    assert(m_plan.empty() || m_plan.back().z <= z_par + WT_EPSILON); // refuses to add a layer below the last one

    if (m_plan.empty() || m_plan.back().z + WT_EPSILON < z_par) // if we moved to a new layer, we'll add it to m_plan first
        m_plan.push_back(WipeTowerInfo(z_par, layer_height_par));

    if (m_first_layer_idx == size_t(-1) && (!m_sparse_layers_skipped || old_tool != new_tool || m_plan.size() == 1))
        m_first_layer_idx = m_plan.size() - 1;

    if (old_tool == new_tool) // new layer without toolchanges - we are done
        return;

    // this is an actual toolchange - let's calculate depth to reserve on the wipe tower
    // FOrca 0b1f80cd22 (AGPL-3.0): reserve the depth with the widths the lines are emitted at - the
    // outgoing tool rams, the incoming tool wipes. The drawable width stays a structure quantity.
    const float old_pw = tool_line_width(old_tool);
    const float new_pw = tool_line_width(new_tool);
    float ramming_lw = old_pw * m_filpar[old_tool].ramming_line_width_multiplicator;
    float width      = m_wipe_tower_width - m_perimeter_width - 2 * ramming_lw;
    // Orca: For non-SEMM multi-toolhead, ramming_speed contains only flow (not speed), so 0.25f * flow is meaningless.
    // Use the actual multitool_ramming_volume instead.
    float ramming_volume = m_semm
        ? 0.25f * std::accumulate(m_filpar[old_tool].ramming_speed.begin(), m_filpar[old_tool].ramming_speed.end(), 0.f)
        : m_filpar[old_tool].multitool_ramming_volume;
    // Orca #12491: plan with the spacing toolchange_Wipe() will use on this layer.
    const bool first_layer_plan = (m_plan.size() - 1) == m_first_layer_idx;
    ChangeRows rows;
    rows.ramming_line_width = ramming_lw;
    rows.ramming_volume     = ramming_volume;
    rows.ramming_step       = m_filpar[old_tool].ramming_step_multiplicator;
    rows.ramming_spacing    = m_extra_spacing_ramming;
    rows.has_ramming        = tool_ramming_enabled(old_tool); // Orca #15035: what toolchange_Unload() rams on
    rows.wipe_line_width    = new_pw;
    rows.extra_flow         = m_extra_flow;
    rows.wipe_spacing       = wipe_planning_spacing(first_layer_plan);
    rows.wipe_volume        = wipe_volume;
    const ChangeDepth change = plan_change_depth(rows, width, layer_height_par);

    m_plan.back().tool_changes.push_back(WipeTowerInfo::ToolChange(old_tool, new_tool, change.ramming_depth + change.wiping_depth,
                                                                   change.ramming_depth, change.first_wipe_line, wipe_volume));
}

void WipeTower2::plan_local_z_toolchange(float z_par, float layer_height_par, unsigned int old_tool, unsigned int new_tool, float wipe_volume)
{
    assert(m_plan.empty() || m_plan.back().z <= z_par + WT_EPSILON);

    if (m_plan.empty() || m_plan.back().z + WT_EPSILON < z_par)
        m_plan.push_back(WipeTowerInfo(z_par, layer_height_par));

    if (m_first_layer_idx == size_t(-1) && (!m_sparse_layers_skipped || old_tool != new_tool || m_plan.size() == 1))
        m_first_layer_idx = m_plan.size() - 1;

    if (old_tool == new_tool)
        return;

    const float old_pw = tool_line_width(old_tool); // FOrca 0b1f80cd22 (AGPL-3.0), as plan_toolchange()
    const float new_pw = tool_line_width(new_tool);
    float ramming_lw         = old_pw * m_filpar[old_tool].ramming_line_width_multiplicator;
    float width             = m_wipe_tower_width - m_perimeter_width - 2 * ramming_lw;
    float ramming_volume    = m_semm
        ? 0.25f * std::accumulate(m_filpar[old_tool].ramming_speed.begin(), m_filpar[old_tool].ramming_speed.end(), 0.f)
        : m_filpar[old_tool].multitool_ramming_volume;
    float length_to_extrude = volume_to_length(ramming_volume, ramming_lw, layer_height_par);
    bool  has_ramming       = m_enable_filament_ramming || m_filpar[old_tool].multitool_ramming;
    float num_lines         = has_ramming ? std::max(1.0f, std::ceil(length_to_extrude / width)) : 0.f;
    float ramming_depth     = num_lines * ramming_lw * m_filpar[old_tool].ramming_step_multiplicator *
                              m_extra_spacing_ramming;
    float first_wipe_line   = -(width * ((length_to_extrude / width) - int(length_to_extrude / width)) - width);

    float first_wipe_volume = length_to_volume(first_wipe_line, new_pw * m_extra_flow, layer_height_par);
    const bool first_layer_plan = (m_plan.size() - 1) == m_first_layer_idx; // Orca #12491
    float wiping_depth      = get_wipe_depth(wipe_volume - first_wipe_volume, layer_height_par, new_pw, m_extra_flow,
                                             wipe_planning_spacing(first_layer_plan), width);

    m_plan.back().local_z_tool_changes.push_back(
        WipeTowerInfo::ToolChange(old_tool, new_tool, ramming_depth + wiping_depth, ramming_depth, first_wipe_line, wipe_volume));
}

void WipeTower2::plan_local_z_reserve(float z_par, float layer_height_par, size_t reserve_slot_count, float wipe_volume)
{
    if (reserve_slot_count == 0)
        return;

    assert(m_plan.empty() || m_plan.back().z <= z_par + WT_EPSILON);

    if (m_plan.empty() || m_plan.back().z + WT_EPSILON < z_par)
        m_plan.push_back(WipeTowerInfo(z_par, layer_height_par));

    // Mixed nozzle diameters: which tool takes a reserved slot is not known here, so reserve for the
    // widest tool line (the structure width with uniform nozzles).
    float widest_pw = m_perimeter_width;
    for (size_t t = 0; t < m_filpar.size(); ++t)
        widest_pw = std::max(widest_pw, tool_line_width(t));
    const float mini_wipe_depth = m_local_z_wipe_tower_purge_lines * widest_pw * m_extra_spacing_wipe;
    const float wipe_width      = std::max(0.f, m_wipe_tower_width - 3.f * m_perimeter_width);
    const float wiping_depth    = wipe_width > WT_EPSILON ?
                                      get_wipe_depth(std::max(0.f, wipe_volume), layer_height_par, widest_pw, m_extra_flow,
                                                     m_extra_spacing_wipe, wipe_width) :
                                      0.f;

    float max_ramming_depth = 0.f;
    if (wipe_width > WT_EPSILON) {
        for (size_t t = 0; t < m_filpar.size(); ++t) {
            const FilamentParameters& filament = m_filpar[t];
            const bool do_ramming = (m_semm && m_enable_filament_ramming) || filament.multitool_ramming;
            if (!do_ramming || filament.ramming_speed.empty())
                continue;

            const float tool_pw    = tool_line_width(t); // FOrca 0b1f80cd22 (AGPL-3.0): each tool rams at its own width
            const float line_width = tool_pw * filament.ramming_line_width_multiplicator;
            const float line_step =
                (tool_pw * filament.ramming_line_width_multiplicator * filament.ramming_step_multiplicator) *
                m_extra_spacing_ramming;
            if (line_width <= WT_EPSILON || line_step <= WT_EPSILON)
                continue;

            const float ramming_volume = m_semm
                ? 0.25f * std::accumulate(filament.ramming_speed.begin(), filament.ramming_speed.end(), 0.f)
                : filament.multitool_ramming_volume;
            const float length_to_extrude = volume_to_length(ramming_volume, line_width, layer_height_par);
            const float ramming_depth =
                (std::max(1.0f, std::ceil(length_to_extrude / wipe_width)) * line_step);
            max_ramming_depth = std::max(max_ramming_depth, ramming_depth);
        }
    }

    const float full_toolchange_depth = max_ramming_depth + wiping_depth;
    const float slot_depth =
        std::max(2.5f * m_perimeter_width, std::max(mini_wipe_depth + m_perimeter_width, full_toolchange_depth + m_perimeter_width));

    WipeTowerInfo &layer = m_plan.back();
    layer.local_z_reserve_slot_depth = std::max(layer.local_z_reserve_slot_depth, slot_depth);
    layer.local_z_reserve_slot_count += reserve_slot_count;
}

void WipeTower2::plan_tower()
{
    // Calculate m_wipe_tower_depth (maximum depth for all the layers) and propagate depths downwards
    m_wipe_tower_depth = 0.f;
    for (auto& layer : m_plan)
        layer.depth = 0.f;
    m_wipe_tower_height = m_plan.empty() ? 0.f : m_plan.back().z;
    m_current_height    = 0.f;

    for (int layer_index = int(m_plan.size()) - 1; layer_index >= 0; --layer_index) {
        float this_layer_depth    = std::max(m_plan[layer_index].depth, m_plan[layer_index].planned_depth());
        m_plan[layer_index].depth = this_layer_depth;

        if (this_layer_depth > m_wipe_tower_depth - m_perimeter_width)
            m_wipe_tower_depth = this_layer_depth + m_perimeter_width;

        for (int i = layer_index - 1; i >= 0; i--) {
            if (m_plan[i].depth - this_layer_depth < 2 * m_perimeter_width)
                m_plan[i].depth = this_layer_depth;
        }
    }

    // Orca #11831: prime_tower_brim_width -1 is the "auto" brim, sized from the tower height as
    // WipeTower (Type1) and estimate_wipe_tower_footprint() do. Resolved here, once the height is
    // known and before the first layer lays the brim; this generator used to read -1 as no brim at
    // all while the plate preview and the clearance checks reserved the auto brim.
    if (m_wipe_tower_brim_width < 0.f)
        m_wipe_tower_brim_width = WipeTower::get_auto_brim_by_height(m_wipe_tower_height);
}

// No caller. If revived for a banded tower, take the shell's change from block_shell_index() (D7), not the per-layer rule.
void WipeTower2::save_on_last_wipe()
{
    for (m_layer_info = m_plan.begin(); m_layer_info < m_plan.end(); ++m_layer_info) {
        set_layer(m_layer_info->z, m_layer_info->height, 0, m_layer_info->z == m_plan.front().z, m_layer_info->z == m_plan.back().z);
        if (m_layer_info->tool_changes.size() == 0) // we have no way to save anything on an empty layer
            continue;

        // Which toolchange will finish_layer extrusions be subtracted from?
        int idx = first_toolchange_to_nonsoluble(m_layer_info->tool_changes);

        if (idx == -1) {
            // In this case, finish_layer will be called at the very beginning.
            finish_layer().total_extrusion_length_in_plane();
        }

        for (int i = 0; i < int(m_layer_info->tool_changes.size()); ++i) {
            auto& toolchange = m_layer_info->tool_changes[i];
            emit_planned_tool_change(&toolchange);

            if (i == idx) {
                float width = m_wipe_tower_width - 3 * m_perimeter_width; // width we draw into

                float volume_to_save           = length_to_volume(finish_layer().total_extrusion_length_in_plane(), m_perimeter_width,
                                                                  m_layer_info->height);
                float volume_left_to_wipe      = std::max(m_filpar[toolchange.new_tool].filament_minimal_purge_on_wipe_tower,
                                                          toolchange.wipe_volume_total - volume_to_save);
                // FOrca 0b1f80cd22 (AGPL-3.0): the finish layer (volume_to_save) is structure width; the wipe
                // is laid by new_tool at its own width, as in plan_toolchange() and toolchange_Wipe().
                const float wipe_pw = tool_line_width(toolchange.new_tool);
                float volume_we_need_depth_for = std::max(0.f, volume_left_to_wipe - length_to_volume(toolchange.first_wipe_line,
                                                                                                      wipe_pw * m_extra_flow,
                                                                                                      m_layer_info->height));
                // Orca #12491: same spacing toolchange_Wipe() uses on this layer.
                float depth_to_wipe = get_wipe_depth(volume_we_need_depth_for, m_layer_info->height, wipe_pw, m_extra_flow,
                                                     wipe_planning_spacing(is_first_layer()), width);

                toolchange.required_depth = toolchange.ramming_depth + depth_to_wipe;
                toolchange.wipe_volume    = volume_left_to_wipe;
            }
        }
    }
}

// Return the index of the toolchange whose new filament prints the layer's finish extrusions (sparse
// infill, wall and brim), or -1 to print them with the layer's incoming filament before any toolchange.
// Orca #15035 (first_toolchange_to_nonsoluble_nonsupport, like the Type1 tower): neither a soluble nor a
// support filament prints the shell when another filament is on the layer.
int WipeTower2::first_toolchange_to_nonsoluble(const std::vector<WipeTowerInfo::ToolChange>& tool_changes) const
{
    if (tool_changes.empty())
        return -1;
    auto is_wall_filament = [this](size_t tool) { return !m_filpar[tool].is_soluble && !m_filpar[tool].is_support; };
    for (size_t idx = 0; idx < tool_changes.size(); ++idx) {
        if (is_wall_filament(tool_changes[idx].new_tool))
            return idx;
    }
    // A forced wipe tower filament that is not changed to on this layer: the incoming filament, as before.
    if (m_wipe_tower_filament_forced || is_wall_filament(tool_changes.front().old_tool))
        return -1;
    // Only support or soluble filaments on this layer: the first toolchange (upstream keeps it there so
    // its depth and wipe volume accounting still applies).
    return 0;
}

bool WipeTower2::layer_has_soluble_toolchange(const WipeTowerInfo &layer) const
{
    auto has_soluble = [this](const std::vector<WipeTowerInfo::ToolChange> &tool_changes) {
        return std::any_of(tool_changes.begin(), tool_changes.end(), [this](const WipeTowerInfo::ToolChange &toolchange) {
            return m_filpar[toolchange.new_tool].is_soluble || m_filpar[toolchange.old_tool].is_soluble;
        });
    };

    return has_soluble(layer.local_z_tool_changes) || has_soluble(layer.tool_changes);
}

float WipeTower2::cumulative_toolchange_depth_before(const WipeTowerInfo::ToolChange *tool_change) const
{
    if (tool_change == nullptr || m_layer_info == m_plan.end())
        return 0.f;

    float depth = 0.f;
    for (const WipeTowerInfo::ToolChange &entry : m_layer_info->local_z_tool_changes) {
        if (&entry == tool_change)
            return depth;
        depth += entry.required_depth;
    }
    for (const WipeTowerInfo::ToolChange &entry : m_layer_info->tool_changes) {
        if (&entry == tool_change)
            return depth;
        depth += entry.required_depth;
    }

    return depth;
}

float WipeTower2::stagger_offset_for(size_t layer_id, const WipeTowerInfo::ToolChange &tc, size_t tc_idx_in_normal) const
{
    // Guard: the extra set_layer for the end-of-print purge sits at
    // m_num_layer_changes == m_plan.size(). tool_change(-1) is unload-only and
    // never reaches Wipe, but skip-point / offset queries still go through here.
    // Keep the check so a future Wipe call cannot hop the final purge.
    const bool is_final_purge = !m_plan.empty() && m_num_layer_changes == m_plan.size();
    // Edge (material blocks): a split change's wipe has its own box, block_wipe_depth deep.
    const float required_depth = tc.block_split ? tc.ramming_depth + tc.block_wipe_depth : tc.required_depth;
    return WipeTower2::stagger_offset_for(m_stagger_toolchange_start, layer_id, m_first_layer_idx, tc_idx_in_normal, tc.is_interface,
                                          tool_line_width(tc.new_tool) * m_extra_spacing_wipe, required_depth, tc.ramming_depth,
                                          tool_line_width(tc.new_tool) * m_extra_flow, is_final_purge);
}

static WipeTower::ToolChangeResult merge_tcr(WipeTower::ToolChangeResult& first, WipeTower::ToolChangeResult& second,
                                             const std::vector<WipeTower2::FilamentParameters>& filpar,
                                             bool use_firmware_retraction)
{
    assert(first.new_tool == second.initial_tool);
    WipeTower::ToolChangeResult out = first;
    // Edge: a banded tower merges a result twice (a fill behind its change, then a finish in front of it), so keep
    // the crossings either part already has.
    out.crossing_before_change = first.crossing_before_change || second.crossing_before_change;
    out.crossing_after_change  = first.crossing_after_change || second.crossing_after_change;
    if (first.end_pos != second.start_pos) {
        const std::string travel = "G1 X" + Slic3r::float_to_string_decimal_point(second.start_pos.x(), 3) + " Y" +
                                   Slic3r::float_to_string_decimal_point(second.start_pos.y(), 3) + " F7200\n";
        // Orca #18464: this travel crosses the tower with the nozzle primed. append_tcr2 fills the placeholders
        // with the retraction and lift of the crossing filament, as for any other travel; the feedrate
        // the unretract sets is reset for the tower moves that follow. Firmware retraction retracts
        // whatever the retraction length, 0 included.
        // Edge: a finish in front (first.is_finish_first) crosses before the change, with the old filament; a change
        // in front crosses after it, with the new one. Each side gets its own placeholders, filled once.
        const bool before_change = first.is_finish_first;
        bool&      site          = before_change ? out.crossing_before_change : out.crossing_after_change;
        bool       retract       = false;
        // A side has at most one crossing (one finish in front, one fill behind); a second one stays primed rather
        // than repeat a retraction append_tcr2 builds once.
        if (!site && first.new_tool >= 0 && size_t(first.new_tool) < filpar.size()) {
            const WipeTower2::FilamentParameters& crossing_filament = filpar[size_t(first.new_tool)];
            retract = (crossing_filament.retract_length > 0.f || use_firmware_retraction)
                && (second.start_pos - first.end_pos).norm() >= crossing_filament.retract_min_travel;
        }
        if (retract) {
            site = true;
            const std::string side = before_change ? "before_change]\n" : "after_change]\n";
            out.gcode += "[wipe_tower_crossing_retraction_" + side + travel + "[wipe_tower_crossing_deretraction_" + side + "G1 F7200\n";
        } else
            out.gcode += travel;
    }
    out.gcode += second.gcode;
    out.extrusions.insert(out.extrusions.end(), second.extrusions.begin(), second.extrusions.end());
    out.end_pos      = second.end_pos;
    out.wipe_path    = second.wipe_path;
    out.initial_tool = first.initial_tool;
    out.new_tool     = second.new_tool;
    return out;
}

// For each layer, compute gap positions on the outer wall where B filament will enter.
// Gap X: on the wall closest to where ramming ends. Gap Y: ramming end + turnaround step + half line widths.
void WipeTower2::get_all_wall_skip_points()
{
    m_wall_skip_points.clear();
    m_wall_skip_points.resize(m_plan.size());
    m_interface_gap_points.clear();
    m_interface_gap_points.resize(m_plan.size());

    // Tower interface run-in gaps are also cut into the GAP_LAYERS - 1 layers below. generate()
    // turns the tower 180 degrees every layer and centres a shallower layer with m_y_shift, so a
    // gap point is carried over to the frame of the layer it goes on.
    std::vector<float> y_shift(m_plan.size(), 0.f);
    {
        float shift = m_y_shift;
        for (size_t layer_id = 0; layer_id < m_plan.size(); ++layer_id) {
            // D3 follow-up: generate()'s shift of a banded tower's layer (shrunk bands are not centred).
            if (const std::optional<float> banded = block_layer_y_shift(layer_id, m_plan[layer_id].depth))
                shift = *banded;
            else if (m_plan[layer_id].depth < m_wipe_tower_depth - m_perimeter_width)
                shift = (m_wipe_tower_depth - m_plan[layer_id].depth - m_perimeter_width) / 2.f;
            y_shift[layer_id] = shift;
        }
    }
    const Vec2f center(m_wipe_tower_width / 2.f, m_wipe_tower_depth / 2.f);

    for (size_t layer_id = 0; layer_id < m_plan.size(); ++layer_id) {
        auto& layer = m_plan[layer_id];
        if (layer.tool_changes.empty()) continue;

        std::vector<Vec2f> skip_points;
        float              process_depth = 0.f;

        for (size_t tc_idx = 0; tc_idx < layer.tool_changes.size(); ++tc_idx) {
            auto& tc = layer.tool_changes[tc_idx];
            // Gap on wall closest to where ramming ends; Y at ramming-wiping boundary
            bool do_ramming = (m_semm && m_enable_filament_ramming) || m_filpar[tc.old_tool].multitool_ramming;
            float x = (predict_ramming_end_x((int) tc.old_tool, layer.height) < m_wipe_tower_width / 2.f) ? 0.f : m_wipe_tower_width;
            float y = process_depth + (do_ramming ? tc.ramming_depth : 0.f) + m_perimeter_width / 2.f;
            // Edge (material blocks): at the wipe start in its band (a split change enters at its wipe).
            if (m_blocks_active)
                y = tc.block_split || !do_ramming ? banded_first_wipe_row_y(tc, layer_id == m_first_layer_idx) :
                                                    tc.block_ram_y + tc.ramming_depth + m_perimeter_width / 2.f;
            y += stagger_offset_for(layer_id, tc, tc_idx);
            skip_points.emplace_back(x, y);
            process_depth += tc.required_depth;

            if (tc.run_in) {
                // The run-in enters through this very gap. Listed for this layer as well, so that the
                // brim loops around the wall get it too (combined_gaps() drops the duplicate).
                tc.run_in_cross = Vec2f(x, y);
                for (int below = 0; below < TowerInterface::GAP_LAYERS && below <= int(layer_id); ++below) {
                    const size_t lower = layer_id - below;
                    Vec2f        p     = Vec2f(x, y + y_shift[layer_id]) - center;
                    if (below % 2 == 1)
                        p = -p;
                    p += center - Vec2f(0.f, y_shift[lower]);
                    m_interface_gap_points[lower].push_back({ p, p.x() < m_wipe_tower_width / 2.f });
                }
            }
        }
        m_wall_skip_points[layer_id] = std::move(skip_points);
    }
}

void WipeTower2::plan_interfaces()
{
    m_run_in_reserve = 0.f;
    std::vector<unsigned int> filaments;
    for (size_t layer_id = 0; layer_id < m_plan.size(); ++layer_id)
        for (WipeTowerInfo::ToolChange &tc : m_plan[layer_id].tool_changes) {
            // The tower's first layer is never an interface (Bambu Studio: "first layer never be contact").
            // Edge (material blocks, D8): on a banded layer the purge lands on its band, so the trigger compares the new
            // filament with what lies under its wipe there (plan_block_substrates()) instead of with the old filament.
            // The staggered row is the one a change that is no interface prints; an interface then prints unstaggered
            // (stagger_offset_for()), and its slow first row follows the row it prints.
            const bool banded = m_blocks_active && layer_id <= m_block_last_layer;
            size_t     from   = tc.old_tool;
            if (banded && tc.block_substrate_staggered >= 0)
                from = size_t(tc.block_substrate_staggered);
            tc.is_interface = m_interface.any() && layer_id != m_first_layer_idx &&
                           TowerInterface::triggers(m_interface.trigger, m_filpar[from].kind, m_filpar[tc.new_tool].kind);
            if (banded && tc.is_interface) {
                tc.block_substrate_tool = tc.block_substrate_flat;
                tc.block_slow_first_row = block_substrate_foreign(tc);
            }
            tc.run_in    = tc.is_interface && m_interface.run_in && m_use_gap_wall && m_filpar[tc.new_tool].run_in_distance > EPSILON;
            for (size_t f : { tc.old_tool, tc.new_tool })
                if (std::find(filaments.begin(), filaments.end(), (unsigned int) f) == filaments.end())
                    filaments.push_back((unsigned int) f);
        }
    if (m_interface.run_in && m_use_gap_wall) {
        std::vector<TowerInterface::FilamentKind> kinds;
        std::vector<float>                        distances;
        for (const FilamentParameters &fp : m_filpar) {
            kinds.push_back(fp.kind);
            distances.push_back(fp.run_in_distance);
        }
        m_run_in_reserve = float(TowerInterface::run_in_reserve(m_interface, kinds, distances, filaments, m_perimeter_width));
    }
}

std::vector<TowerInterface::GapPoint> WipeTower2::interface_gaps_of_layer() const
{
    const size_t layer_id = size_t(m_layer_info - m_plan.begin());
    return layer_id < m_interface_gap_points.size() ? m_interface_gap_points[layer_id] : std::vector<TowerInterface::GapPoint>();
}

std::vector<TowerInterface::GapPoint> WipeTower2::combined_gaps(const std::vector<Vec2f>                     &skip_points,
                                                                const std::vector<TowerInterface::GapPoint> &interface_gaps) const
{
    std::vector<TowerInterface::GapPoint> out;
    for (const Vec2f &p : skip_points)
        out.push_back({ p, p.x() < m_wipe_tower_width / 2.f });
    for (const TowerInterface::GapPoint &g : interface_gaps)
        if (std::none_of(skip_points.begin(), skip_points.end(), [&g](const Vec2f &p) { return (p - g.pos).squaredNorm() < 1e-6f; }))
            out.push_back(g);
    return out;
}

void WipeTower2::interface_before_wipe(WipeTowerWriter2 &writer, const WipeTowerInfo::ToolChange &tool_change)
{
    const FilamentParameters &fp = m_filpar[tool_change.new_tool];
    writer.append("; tower interface\n");
    // Orca #15144: with wait_for_temp_on_wipe_tower the toolchange already blocked for the interface temperature.
    if (m_interface.temp && fp.interface_temperature != fp.temperature &&
        !(m_wait_for_temp_on_wipe_tower && fp.interface_temperature > 0))
        writer.append(GCodeWriter::set_temperature(fp.interface_temperature, m_gcode_flavor, true, -1, "tower interface temperature"));
    // Orca #12266: the normal temperature goes back on now, without a wait, so the nozzle cools during the purge.
    // Edge: only from an interface temperature above it; heating up needs the wait of interface_after_wipe().
    if (m_interface.temp && fp.interface_temperature > fp.temperature && m_interface.cooldown_during_tower)
        writer.append(GCodeWriter::set_temperature(fp.temperature, m_gcode_flavor, false, -1, "tower interface cool down during tower"));

    const Vec2f start  = writer.pos();
    bool        primed = false;
    if (tool_change.run_in) {
        // Out through the gap this change's purge was given, along the wall-crossing line, then run
        // in along the same line: nothing is ever dragged over the wall.
        const Vec2f cross  = tool_change.run_in_cross;
        const float side   = cross.x() < m_wipe_tower_width / 2.f ? -1.f : 1.f;
        const float alpha  = m_wipe_tower_rotation_angle * float(M_PI / 180.);
        auto        to_bed = [&writer, alpha, this](const Vec2f &p) -> Vec2f {
            return Vec2f(Eigen::Rotation2Df(alpha) * writer.rotate(p)) + m_wipe_tower_pos;
        };
        const float dist = TowerInterface::clamp_to_bed(cross, Vec2f(side, 0.f), fp.run_in_distance, to_bed, m_shared_bed);
        if (dist > EPSILON) {
            const Vec2f inside(side < 0.f ? m_perimeter_width : m_wipe_tower_width - m_perimeter_width, cross.y());
            const Vec2f outside     = cross + Vec2f(side * dist, 0.f);
            const float purge_speed = std::min(m_wipe_tower_max_purge_speed * 60.f, m_infill_speed * 60.f);
            writer.append("; tower interface run-in\n").travel(inside, m_travel_speed * 60.f).travel(outside);
            if (m_interface.extra_prime) {
                writer.prime(fp.extra_prime_length + TowerInterface::EXTRA_PRIME_BASE, TowerInterface::PRIME_FEEDRATE);
                primed = true;
            }
            // At the speed toolchange_Wipe starts its first line at.
            writer.extrude(inside, 0.33f * purge_speed).extrude(start, 0.33f * purge_speed);
        }
    }
    if (m_interface.extra_prime && ! primed)
        writer.prime(fp.extra_prime_length + TowerInterface::EXTRA_PRIME_BASE, TowerInterface::PRIME_FEEDRATE);
}

void WipeTower2::interface_after_wipe(WipeTowerWriter2 &writer, const WipeTowerInfo::ToolChange &tool_change)
{
    const FilamentParameters &fp = m_filpar[tool_change.new_tool];
    // Back to the normal temperature; wait only if that means heating up. With the cool-down during the tower
    // (Orca #12266) a hotter nozzle went back before the purge.
    const bool heating = fp.temperature > fp.interface_temperature;
    if (m_interface.temp && fp.interface_temperature != fp.temperature && (heating || !m_interface.cooldown_during_tower))
        writer.append(GCodeWriter::set_temperature(fp.temperature, m_gcode_flavor, heating, -1,
                                                   "tower interface done, normal temperature"));
}

// Return pre-computed gap points for a given layer, with bounds check.
std::vector<Vec2f> WipeTower2::get_wall_skip_points(size_t layer_id)
{
    if (layer_id < m_wall_skip_points.size())
        return m_wall_skip_points[layer_id];
    return {};
}
// Processes vector m_plan and calls respective functions to generate G-code for the wipe tower.
// Normal per-layer toolchanges are appended into "result", while Local-Z phase-b toolchanges are
// emitted into "local_z_result" so G-code can consume them before the nominal layer loop.
void WipeTower2::generate(std::vector<std::vector<WipeTower::ToolChangeResult>>& result,
                          std::vector<std::vector<WipeTower::ToolChangeResult>>& local_z_result)
{
    if (m_plan.empty())
        return;

    // Orca #15841: before planning, since the layer heights this rewrites feed the extrusion flow of
    // every later pass. Edge: a layer with Local-Z tool changes or reserve slots purges at its own z
    // just like a nominal tool change, so it is not sparse; and a Local-Z tool change leaves its new
    // filament loaded too (the nominal ones of the layer follow it, see the loop below).
    if (m_sparse_layers_combined) {
        auto tool_after = [](const WipeTowerInfo &layer, size_t tool) -> size_t {
            if (! layer.tool_changes.empty())
                return layer.tool_changes.back().new_tool;
            if (! layer.local_z_tool_changes.empty())
                return layer.local_z_tool_changes.back().new_tool;
            return tool;
        };
        size_t start_tool = m_current_tool;
        for (const WipeTowerInfo &layer : m_plan) {
            if (! layer.local_z_tool_changes.empty()) {
                start_tool = layer.local_z_tool_changes.front().old_tool;
                break;
            }
            if (! layer.tool_changes.empty()) {
                start_tool = layer.tool_changes.front().old_tool;
                break;
            }
        }
        combine_sparse_wipe_tower_plan(
            m_plan, m_filpar, m_first_layer_idx, start_tool,
            [](const WipeTowerInfo &layer) {
                return layer.tool_changes.empty() && layer.local_z_tool_changes.empty() && layer.local_z_reserve_slot_count == 0;
            },
            tool_after);
    }

    plan_tower();
    // Edge (consistent layer time PR 5): the time tower keeps one depth, at least the stability minimum.
    apply_time_tower_depth();

    // Edge (material blocks): the bands replace plan_tower()'s depths; a rib tower is squared from their depth
    // and re-planned at the square width below, then banded again (the two passes of Type 1's plan_tower_new).
    m_blocks_active = material_blocks_wanted();
    if (m_blocks_active) {
        // D6: plan the Local-Z changes with the nominal changes' ramming rule (set_toolchange(): ram only when
        // toolchange_Unload() will), as the rib re-plan below does too. plan_local_z_toolchange() also reserves ram rows
        // when the printer's ramming is on and the filament does not ram; in a split those rows would sit in the old band
        // unlaid. Only banded towers: the plain tower keeps today's Local-Z plan.
        for (size_t idx = 0; idx < m_plan.size(); ++idx)
            for (auto &toolchange : m_plan[idx].local_z_tool_changes)
                toolchange = set_toolchange(toolchange.old_tool, toolchange.new_tool, m_plan[idx].height, toolchange.wipe_volume,
                                            idx == m_first_layer_idx);
        plan_material_blocks();
    }

    if (m_wall_type == int(WipeTowerWallType::wtwRib)) {
        // Edge (consistent layer time PR 5): the time tower is a square of its depth (the estimate's idle depth).
        if (m_time_tower)
            m_wipe_tower_width = m_wipe_tower_depth;
        float square_width = align_ceil(std::sqrt(std::fabs(m_wipe_tower_depth * m_wipe_tower_width)), m_perimeter_width);
        m_wipe_tower_width = square_width;

        int planSize = static_cast<int>(m_plan.size());
        for (int idx = 0; idx < planSize; idx++) {
            for (auto& toolchange : m_plan[idx].tool_changes) {
                toolchange = set_toolchange(toolchange.old_tool, toolchange.new_tool, m_plan[idx].height, toolchange.wipe_volume,
                                            size_t(idx) == m_first_layer_idx);
            }
            for (auto& toolchange : m_plan[idx].local_z_tool_changes) {
                toolchange = set_toolchange(toolchange.old_tool, toolchange.new_tool, m_plan[idx].height, toolchange.wipe_volume,
                                            size_t(idx) == m_first_layer_idx);
            }
        }
        plan_tower(); // need Re-calculate depth
        apply_time_tower_depth();
        if (m_blocks_active)
            plan_material_blocks();
    }

    m_rib_length = planned_rib_length(m_wipe_tower_width, m_wipe_tower_depth, m_wipe_tower_height, m_extra_rib_length,
                                      m_wall_type == int(WipeTowerWallType::wtwRib));
    m_rib_width  = std::min(m_rib_width, std::min(m_wipe_tower_depth, m_wipe_tower_width) / 2.f); // Ensure that the rib wall of the wipetower are attached to the infill.

    // Orca #15035: before any writer runs, so every layer (and the first layer's parks) gets the shift.
    set_rib_offset();

    // Edge (material blocks, D8): after the last band plan, before the interfaces read it.
    if (m_blocks_active)
        plan_block_substrates();
    plan_interfaces();
    if (m_use_gap_wall)
        get_all_wall_skip_points();

    m_layer_info     = m_plan.begin();
    m_current_height = 0.f;
    m_printed_wall.clear();
    m_bed_outline.clear();

    // We don't know which extruder to start with, so take the first actual toolchange on the tower.
    for (const auto& layer : m_plan) {
        if (!layer.local_z_tool_changes.empty()) {
            m_current_tool = layer.local_z_tool_changes.front().old_tool;
            break;
        }
        if (!layer.tool_changes.empty()) {
            m_current_tool = layer.tool_changes.front().old_tool;
            break;
        }
    }

    m_used_filament_length.assign(m_used_filament_length.size(), 0.f); // reset used filament stats
    assert(m_used_filament_length_until_layer.empty());
    m_used_filament_length_until_layer.emplace_back(0.f, m_used_filament_length);

    m_old_temperature = -1; // reset last temperature written in the gcode

    for (const WipeTower2::WipeTowerInfo& layer : m_plan) {
        std::vector<WipeTower::ToolChangeResult> layer_result;
        std::vector<WipeTower::ToolChangeResult> local_z_layer_result;
        BOOST_LOG_TRIVIAL(debug) << "Wipe tower layer plan"
                                 << " z=" << layer.z
                                 << " height=" << layer.height
                                 << " nominal_toolchanges=" << layer.tool_changes.size()
                                 << " local_z_toolchanges=" << layer.local_z_tool_changes.size()
                                 << " reserve_slots=" << layer.local_z_reserve_slot_count
                                 << " planned_depth=" << layer.planned_depth();
        set_layer(layer.z, layer.height, 0, false /*layer.z == m_plan.front().z*/, layer.z == m_plan.back().z);
        m_internal_rotation += 180.f;

        // D3 follow-up: a banded tower places its layers by their live bands (block_layer_y_shift()).
        if (const std::optional<float> banded = block_layer_y_shift(size_t(m_layer_info - m_plan.begin()), m_layer_info->depth))
            m_y_shift = *banded;
        else if (m_layer_info->depth < m_wipe_tower_depth - m_perimeter_width)
            m_y_shift = (m_wipe_tower_depth - m_layer_info->depth - m_perimeter_width) / 2.f;

        if (m_blocks_active && size_t(m_layer_info - m_plan.begin()) <= m_block_last_layer) {
            // Edge (material blocks): a banded layer, its Local-Z changes too (D6).
            generate_banded_layer(layer_result, local_z_layer_result);
        } else {
            int idx = first_toolchange_to_nonsoluble(layer.tool_changes);
            WipeTower::ToolChangeResult finish_layer_tcr;

            for (const WipeTowerInfo::ToolChange &toolchange : layer.local_z_tool_changes)
                local_z_layer_result.emplace_back(emit_planned_tool_change(&toolchange));

            if (idx == -1) {
                // If there is no nominal-layer toolchange switching to non-soluble,
                // finish_layer still runs after any Local-Z toolchanges already planned
                // onto this tower layer.
                finish_layer_tcr = finish_layer();
            }

            for (int i = 0; i < int(layer.tool_changes.size()); ++i) {
                layer_result.emplace_back(emit_planned_tool_change(&layer.tool_changes[i]));
                if (i == idx) // finish_layer will be called after this toolchange
                    finish_layer_tcr = finish_layer();
            }

            if (layer_result.empty()) {
                // there is nothing to merge finish_layer with
                layer_result.emplace_back(std::move(finish_layer_tcr));
            } else {
                if (idx == -1) {
                    layer_result[0]              = merge_tcr(finish_layer_tcr, layer_result[0], m_filpar, m_use_firmware_retraction);
                    layer_result[0].force_travel = true;
                } else
                    layer_result[idx] = merge_tcr(layer_result[idx], finish_layer_tcr, m_filpar, m_use_firmware_retraction);
            }
        }

        if (layer.combined_away)
            for (WipeTower::ToolChangeResult &tcr : layer_result)
                tcr.combined_away = true;

        result.emplace_back(std::move(layer_result));
        local_z_result.emplace_back(std::move(local_z_layer_result));

        if (m_used_filament_length_until_layer.empty() || m_used_filament_length_until_layer.back().first != layer.z)
            m_used_filament_length_until_layer.emplace_back();
        m_used_filament_length_until_layer.back() = std::make_pair(layer.z, m_used_filament_length);
    }
}

// ---- Edge: Type 2 material-category bands (tests/design_type2_tower_material_blocks.md, PR 1) -------------------

bool WipeTower2::material_blocks_wanted() const
{
    if (!m_material_blocks || m_plan.empty())
        return false;
    std::vector<int> categories;
    bool             local_z   = false;
    bool             reserve   = false;
    auto add_categories = [this, &categories](const std::vector<WipeTowerInfo::ToolChange> &changes) {
        for (const WipeTowerInfo::ToolChange &tc : changes) {
            for (size_t tool : {tc.old_tool, tc.new_tool}) {
                const int category = tool < m_filpar.size() ? m_filpar[tool].category : 0;
                if (std::find(categories.begin(), categories.end(), category) == categories.end())
                    categories.push_back(category);
            }
        }
    };
    for (const WipeTowerInfo &layer : m_plan) {
        if (!layer.local_z_tool_changes.empty())
            local_z = true;
        if (layer.local_z_reserve_slot_count > 0)
            reserve = true;
        // D6: a layer's Local-Z (mixed colour sublayer) changes come first, as generate() lays them.
        add_categories(layer.local_z_tool_changes);
        add_categories(layer.tool_changes);
    }
    // One category: nothing to separate, today's tower.
    if (categories.size() < 2)
        return false;
    // D6 (follow-up): Local-Z tool changes are banded like the nominal ones (generate_banded_layer()). Two cases keep
    // today's tower, logged: Local-Z reserve slots (mini purges placed at export; Print plans none today), and Local-Z
    // changes with no sparse layers (export lays a layer's Local-Z purges but not its shell when the layer has no nominal
    // change, which the band fills and the D8 substrate walk do not model).
    if (reserve) {
        BOOST_LOG_TRIVIAL(info) << "Wipe tower material blocks not used: Local-Z reserve slots";
        return false;
    }
    if (local_z && m_sparse_layers_skipped) {
        BOOST_LOG_TRIVIAL(info) << "Wipe tower material blocks not used: Local-Z / mixed colour sublayer tool changes with no sparse layers";
        return false;
    }
    BOOST_LOG_TRIVIAL(info) << "Wipe tower material blocks: " << categories.size() << " categories";
    return true;
}

void WipeTower2::plan_material_blocks()
{
    m_block_last_layer = 0;
    for (size_t li = 0; li < m_plan.size(); ++li)
        if (!m_plan[li].tool_changes.empty() || !m_plan[li].local_z_tool_changes.empty())
            m_block_last_layer = li;

    std::vector<WipeTowerBands::Layer> layers(m_block_last_layer + 1);
    for (size_t li = 0; li <= m_block_last_layer; ++li) {
        WipeTowerInfo &layer = m_plan[li];
        // D6: the layer's Local-Z changes, then its nominal ones (banded_changes()), each a full tower-layer purge.
        for (WipeTowerInfo::ToolChange *tc_ptr : banded_changes(layer)) {
            WipeTowerInfo::ToolChange &tc = *tc_ptr;
            WipeTowerBands::Change change;
            change.old_category   = m_filpar[tc.old_tool].category;
            change.new_category   = m_filpar[tc.new_tool].category;
            change.required_depth = tc.required_depth;
            change.ramming_depth  = tc.ramming_depth;
            tc.block_split        = change.split();
            tc.block_wipe_depth   = 0.f;
            if (tc.block_split) {
                // The wipe on fresh rows: the whole volume, none of it on the ram's last row (plan_toolchange()'s
                // arithmetic with first_wipe_line = 0).
                const float ramming_lw = tool_line_width(tc.old_tool) * m_filpar[tc.old_tool].ramming_line_width_multiplicator;
                const float width      = m_wipe_tower_width - m_perimeter_width - 2 * ramming_lw;
                tc.block_wipe_depth    = get_wipe_depth(tc.wipe_volume, layer.height, tool_line_width(tc.new_tool), m_extra_flow,
                                                        wipe_planning_spacing(li == m_first_layer_idx), width);
            }
            change.split_wipe_depth = tc.block_wipe_depth;
            layers[li].changes.push_back(change);
        }
    }

    // generate() turns every layer by 180 degrees before laying it (m_internal_rotation starts at 0), so even
    // plan layers are printed turned.
    // The guard: a joined box's last wipe row can lie up to half a line past its box top (the wipe loop stops only
    // once a row is past top - line / 2), so its bead edge reaches top + line. With every band one line less half a
    // perimeter width deeper, that edge still ends where the next band's first bead starts (cursor + pw / 2).
    float widest_wipe = m_perimeter_width;
    for (size_t t = 0; t < m_filpar.size(); ++t)
        widest_wipe = std::max(widest_wipe, tool_line_width(t));
    const float guard = std::max(0.f, widest_wipe * m_extra_flow - 0.5f * m_perimeter_width);

    // PR 2: the end-of-print unload rams the last filament into its band on one more layer (Print sets that layer up
    // after generate()). A planner layer of its own makes that band at least as deep as the ram. Only when the tower
    // ends with its last tool change: otherwise the unload keeps today's place (m_block_final_band = -1).
    m_block_final_band = -1;
    size_t last_tool   = m_filpar.size();
    for (const WipeTowerInfo &layer : m_plan) {
        if (!layer.local_z_tool_changes.empty())
            last_tool = layer.local_z_tool_changes.back().new_tool;
        if (!layer.tool_changes.empty())
            last_tool = layer.tool_changes.back().new_tool;
    }
    const bool final_band = m_block_last_layer + 1 == m_plan.size() && last_tool < m_filpar.size();
    if (final_band && final_purge_rams(last_tool)) {
        WipeTowerBands::Change change;
        change.old_category = change.new_category = m_filpar[last_tool].category;
        change.required_depth = change.ramming_depth = ramming_depth_of(last_tool, m_plan.back().height);
        WipeTowerBands::Layer &sizing = layers.emplace_back();
        sizing.changes.push_back(change);
        sizing.sizing_only = true; // laid in the last layer's frame: no use of its own (D3 follow-up)
    }

    // D3 follow-up (design section 10): the bands shrink. Each band is laid up to its category's last use, the bands
    // ordered by last use so they drop out from the back; a stabilisation cone keeps the prism (its centre would jump at
    // every drop and the cone wall would overhang).
    const bool shrink = m_block_shrink && m_wall_type != int(WipeTowerWallType::wtwCone);
    auto       turned = [](size_t li) { return li % 2 == 0; };
    WipeTowerBands::Plan plan = WipeTowerBands::plan(layers, turned, guard, shrink);
    if (shrink && m_wall_type == int(WipeTowerWallType::wtwRib)) {
        // Owner decision F1 (#1288 review): a rib tower narrows no further than its rib floor. The rib diagonals cross at
        // the middle of the whole tower; a laid box that ends below the point where their inner edges meet would leave a
        // hole between the box and the ribs (generate_rib_polygon()'s union) and an open back edge. So every layer stays
        // at least that deep plus one perimeter width: the bands starting below it stay laid (filled as the prism's unused
        // bands are), the bands above it still drop out.
        const float depth = plan.total + m_perimeter_width, width = m_wipe_tower_width;
        const float rib_w = std::min(m_rib_width, std::min(depth, width) / 2.f); // as generate() clamps it
        const float floor = width > EPSILON ? 0.5f * depth - 0.5f * rib_w * std::sqrt(width * width + depth * depth) / width : 0.f;
        if (floor > 0.f)
            plan = WipeTowerBands::plan(layers, turned, guard, shrink, floor);
        m_block_rib_floor = std::max(0.f, floor);
    } else
        m_block_rib_floor = 0.f;
    if (final_band)
        m_block_final_band = plan.band_of(m_filpar[last_tool].category);

    m_block_categories = plan.categories;
    m_block_start      = plan.start;
    m_block_depth      = plan.depth;
    m_block_total      = plan.total;
    // The prism (cone wall) lays every band up to the last tool change.
    // (The rib floor keeps the bands under it laid to the last layer too: plan.last_laid.)
    m_block_last_use   = shrink ? plan.last_laid : std::vector<size_t>(plan.categories.size(), m_block_last_layer);
    m_block_local_start.clear();
    m_block_used.clear();
    m_block_layer_turned.clear();
    m_block_layer_depth.clear();
    m_block_layer_shift.clear();
    for (size_t li = 0; li <= m_block_last_layer; ++li) {
        const WipeTowerBands::LayerPlan &lp = plan.layers[li];
        m_block_local_start.push_back(lp.local_start);
        m_block_used.push_back(lp.used);
        m_block_layer_turned.push_back(lp.turned);
        m_block_layer_depth.push_back(lp.depth);
        m_block_layer_shift.push_back(lp.shift);
        const std::vector<WipeTowerInfo::ToolChange *> changes = banded_changes(m_plan[li]);
        for (size_t k = 0; k < changes.size(); ++k) {
            changes[k]->block_ram_y  = lp.placements[k].ram_cursor;
            changes[k]->block_wipe_y = lp.placements[k].wipe_cursor;
        }
        // The prism (D3): every live band at its full depth; the bands still in use on this layer or above. The wall
        // goes around this footprint, as the plain tower's wall goes around a layer it narrows.
        m_plan[li].depth = lp.depth;
    }
    m_wipe_tower_depth = plan.total + m_perimeter_width;
    plan_block_wall();
    if (block_shrunk())
        BOOST_LOG_TRIVIAL(info) << "Wipe tower material blocks: bands shrink, top layer depth " << m_block_layer_depth.back()
                                << " of " << m_block_total;
}

// D7 (owner go 2026-12-01; design section 11): one wall filament for the whole banded tower. The per-layer rule
// (first_toolchange_to_nonsoluble()) takes the first non-soluble filament each layer changes to, so the wall's material
// changes up the tower (a PLA wall on a TPU wall). The shell (wall, brim, rule 2 fills) only ever moves to another point
// of the layer's own sequence: no tool change is added or removed.
// - The wall filament: non-soluble, non-support and not flexible. Preferred: one that is loaded on the last laid tower
//   layer (it reaches the top), then the one loaded on the most laid banded layers, then the lowest index.
// - Each banded layer, in order: the wall filament, right after the first nominal change to it, or in front of the
//   nominal changes when it is loaded then; else a filament of its category (bonds to the wall below), placed the same
//   way; else the per-layer rule with flexible filaments left out; else the per-layer rule.
// "Loaded" means where the shell can go: the filament loaded when the nominal changes start (after the Local-Z ones)
// and each nominal change's new filament. Not used (the per-layer rule everywhere) with a forced wipe tower filament,
// and with no sparse layers, where finish_layer() takes the first laid layer's brim and speed from the running tool
// change count, which a moved shell would change.
void WipeTower2::plan_block_wall()
{
    const size_t n_layers = std::min(m_block_last_layer + 1, m_plan.size());
    m_block_wall_tool     = -1;
    m_block_shell_idx.assign(n_layers, -1);
    m_block_shell_tool.assign(n_layers, -1);

    // The filament loaded when each banded layer's nominal changes start; the start tool as generate() takes it.
    size_t current = 0;
    for (const WipeTowerInfo &layer : m_plan) {
        if (!layer.local_z_tool_changes.empty()) {
            current = layer.local_z_tool_changes.front().old_tool;
            break;
        }
        if (!layer.tool_changes.empty()) {
            current = layer.tool_changes.front().old_tool;
            break;
        }
    }
    std::vector<size_t> nominal_start(n_layers);
    for (size_t li = 0; li < n_layers; ++li) {
        const WipeTowerInfo &layer = m_plan[li];
        if (!layer.local_z_tool_changes.empty())
            current = layer.local_z_tool_changes.back().new_tool;
        else if (!layer.tool_changes.empty())
            current = layer.tool_changes.front().old_tool;
        nominal_start[li] = current;
        if (!layer.tool_changes.empty())
            current = layer.tool_changes.back().new_tool;
    }

    auto wall_ok = [this](size_t tool, bool flexible_ok) {
        return tool < m_filpar.size() && !m_filpar[tool].is_soluble && !m_filpar[tool].is_support &&
               (flexible_ok || !m_filpar[tool].is_flexible);
    };
    // Where the shell goes for the first filament that `pick` accepts: right after the first nominal change to it, else in
    // front of the nominal changes when the filament loaded then is accepted; nullopt when none is.
    auto position = [&](size_t li, auto &&pick) -> std::optional<int> {
        const std::vector<WipeTowerInfo::ToolChange> &changes = m_plan[li].tool_changes;
        for (size_t k = 0; k < changes.size(); ++k)
            if (pick(changes[k].new_tool))
                return int(k);
        if (pick(nominal_start[li]))
            return -1;
        return std::nullopt;
    };

    const bool wanted = m_block_one_wall && !m_wipe_tower_filament_forced && !m_sparse_layers_skipped;
    if (wanted) {
        // Per filament: the laid banded layers it is loaded on (where the shell can go), and whether it is loaded on the
        // last laid layer of the tower (above the last tool change, that is the last filament loaded).
        std::vector<size_t> layers_loaded(m_filpar.size(), 0);
        std::vector<bool>   on_last(m_filpar.size(), false);
        size_t              last_laid = size_t(-1);
        for (size_t li = 0; li < n_layers; ++li) {
            if (!plan_layer_laid(li))
                continue;
            std::vector<size_t> loaded = { nominal_start[li] };
            for (const WipeTowerInfo::ToolChange &tc : m_plan[li].tool_changes)
                if (std::find(loaded.begin(), loaded.end(), tc.new_tool) == loaded.end())
                    loaded.push_back(tc.new_tool);
            for (size_t t : loaded)
                if (t < layers_loaded.size())
                    ++layers_loaded[t];
            last_laid = li;
        }
        bool above = false;
        for (size_t li = n_layers; li < m_plan.size(); ++li)
            above |= plan_layer_laid(li);
        if (above) {
            if (current < on_last.size())
                on_last[current] = true;
        } else if (last_laid != size_t(-1)) {
            if (nominal_start[last_laid] < on_last.size())
                on_last[nominal_start[last_laid]] = true;
            for (const WipeTowerInfo::ToolChange &tc : m_plan[last_laid].tool_changes)
                if (tc.new_tool < on_last.size())
                    on_last[tc.new_tool] = true;
        }
        for (size_t t = 0; t < m_filpar.size(); ++t) {
            if (!wall_ok(t, false) || layers_loaded[t] == 0)
                continue;
            const int best = m_block_wall_tool;
            if (best < 0 || (on_last[t] && !on_last[size_t(best)]) ||
                (on_last[t] == on_last[size_t(best)] && layers_loaded[t] > layers_loaded[size_t(best)]))
                m_block_wall_tool = int(t);
        }
    }

    size_t tiers[5] = { 0, 0, 0, 0, 0 }; // wall filament, its category, not flexible, per-layer rule, not laid
    for (size_t li = 0; li < n_layers; ++li) {
        const std::vector<WipeTowerInfo::ToolChange> &changes = m_plan[li].tool_changes;
        int                                           idx     = first_toolchange_to_nonsoluble(changes);
        size_t                                        tier    = 3;
        if (m_block_wall_tool >= 0) {
            const size_t w   = size_t(m_block_wall_tool);
            const int    cat = m_filpar[w].category;
            const std::optional<int> own      = position(li, [w](size_t t) { return t == w; });
            const std::optional<int> same_cat = own ? own : position(li, [&](size_t t) { return wall_ok(t, false) && m_filpar[t].category == cat; });
            const std::optional<int> rigid    = same_cat ? same_cat : position(li, [&](size_t t) { return wall_ok(t, false); });
            if (rigid) {
                idx  = *rigid;
                tier = own ? 0 : same_cat ? 1 : 2;
            }
        }
        m_block_shell_idx[li]  = idx;
        m_block_shell_tool[li] = int(idx >= 0 ? changes[size_t(idx)].new_tool : nominal_start[li]);
        ++tiers[plan_layer_laid(li) ? tier : 4];
    }
    if (m_block_wall_tool >= 0)
        BOOST_LOG_TRIVIAL(info) << "Wipe tower material blocks: wall filament " << m_block_wall_tool + 1 << " on " << tiers[0]
                                << " layers, its category on " << tiers[1] << ", another rigid filament on " << tiers[2]
                                << ", the per-layer rule on " << tiers[3];
}

int WipeTower2::block_shell_index(size_t li) const
{
    if (li < m_block_shell_idx.size())
        return m_block_shell_idx[li];
    return li < m_plan.size() ? first_toolchange_to_nonsoluble(m_plan[li].tool_changes) : -1;
}

bool WipeTower2::block_shrunk() const
{
    return m_blocks_active && !m_block_last_use.empty() &&
           std::any_of(m_block_last_use.begin(), m_block_last_use.end(), [this](size_t l) { return l < m_block_last_layer; });
}

bool WipeTower2::block_band_live(size_t layer_idx, size_t band) const
{
    return band < m_block_last_use.size() && layer_idx <= m_block_last_use[band];
}

std::optional<float> WipeTower2::block_layer_y_shift(size_t layer_idx, float depth) const
{
    // An unshrunk banded tower keeps the plain tower's arithmetic (every banded layer is the full depth: no shift).
    if (!block_shrunk())
        return std::nullopt;
    if (layer_idx <= m_block_last_layer && layer_idx < m_block_layer_shift.size())
        return m_block_layer_shift[layer_idx];
    // Above the last tool change (a smooth timelapse keeps laying the tower): the plain tower's centring, about the last
    // banded layer's footprint [0, top + pw] instead of the whole tower. The writer maps local y to y + shift unturned and
    // to (total + pw) - y - shift turned (even layers).
    const float top = m_block_layer_depth.back();
    if (is_rib_wall()) {
        // F1: a rib tower's box keeps its back wall line at least one perimeter width past the rib floor (where the ribs'
        // inner edges meet), so the rib union has no hole; centred when that already holds, never past the top's back line.
        const float pw   = m_perimeter_width;
        const float back = std::min(top + pw, std::max(0.5f * (top + depth) + pw, m_block_rib_floor + pw));
        return layer_idx % 2 == 0 ? m_block_total + pw - back : back - depth - pw;
    }
    return layer_idx % 2 == 0 ? m_block_total - 0.5f * (depth + top) : 0.5f * (top - depth);
}

WipeTower::box_coordinates WipeTower2::band_fill_box(size_t layer_idx, size_t band) const
{
    const float ls = m_block_local_start[layer_idx][band];
    const float d  = m_block_depth[band];
    const float u  = m_block_used[layer_idx][band];
    // As finish_layer() leaves one perimeter width above the tool changes. A banded box keeps its beads in
    // [cursor + pw / 2, top + pw / 2] (banded_first_wipe_row_y()), so a fill whose top line is at the band end
    // touches the next band's first bead (or, for the band laid last, the wall, as today's sparse region does).
    const float y0 = ls + u + m_perimeter_width;
    const float y1 = ls + d;
    return WipeTower::box_coordinates(Vec2f(m_perimeter_width, y0), m_wipe_tower_width - 2 * m_perimeter_width, y1 - y0);
}

std::vector<WipeTower2::WipeTowerInfo::ToolChange *> WipeTower2::banded_changes(WipeTowerInfo &layer)
{
    std::vector<WipeTowerInfo::ToolChange *> out;
    out.reserve(layer.local_z_tool_changes.size() + layer.tool_changes.size());
    for (WipeTowerInfo::ToolChange &tc : layer.local_z_tool_changes)
        out.push_back(&tc);
    for (WipeTowerInfo::ToolChange &tc : layer.tool_changes)
        out.push_back(&tc);
    return out;
}

std::vector<WipeTower2::WipeTowerInfo::ToolChange> WipeTower2::banded_change_list(const WipeTowerInfo &layer)
{
    if (layer.local_z_tool_changes.empty())
        return layer.tool_changes;
    std::vector<WipeTowerInfo::ToolChange> out = layer.local_z_tool_changes;
    out.insert(out.end(), layer.tool_changes.begin(), layer.tool_changes.end());
    return out;
}

void WipeTower2::generate_banded_layer(std::vector<WipeTower::ToolChangeResult> &layer_result,
                                       std::vector<WipeTower::ToolChangeResult> &local_z_layer_result)
{
    const WipeTowerInfo &layer = *m_layer_info;
    const size_t         li    = size_t(m_layer_info - m_plan.begin());
    const size_t         nb    = m_block_categories.size();
    auto band_of_tool = [this](size_t tool) { return block_band_of_tool(tool); };

    // D6: a layer's Local-Z (mixed colour sublayer) changes are full purges on this tower layer, printed before its
    // nominal ones (Local-Z phase-b runs before the nominal extruder loop). They take the first indices of `all`; with
    // none, `all` is the nominal list and everything below is the PR 1 / PR 2 layer.
    const std::vector<WipeTowerInfo::ToolChange> &changes = layer.tool_changes;
    const std::vector<WipeTowerInfo::ToolChange> &local_z = layer.local_z_tool_changes;
    const std::vector<WipeTowerInfo::ToolChange>  all     = banded_change_list(layer);
    const size_t nl         = local_z.size();
    const size_t t0         = all.empty() ? m_current_tool : all.front().old_tool;
    const int    idx        = block_shell_index(li); // D7: the one wall filament where it is loaded
    // fills_for() with this: no band's own fill (band_fill_after() gives change indices, -1 and -2), the rule 2 ones only.
    constexpr int NO_OWN_FILL = -3;

    const std::vector<int> fill_after = band_fill_after(all, t0);

    // Rule 3 and today's soluble rule hold for every band; rule 2 fills solid under its own category's purge
    // on the next layer. PR 2: the next layer the tower lays (no sparse layers leaves out the layers without a tool
    // change, sparse layer combination the ones folded into a later layer), and the first layer as finish_layer()
    // counts it (with no sparse layers, until the second tool change).
    const bool first_layer = is_first_layer() || (m_num_tool_changes <= 1 && m_sparse_layers_skipped);
    size_t     next_idx    = li + 1;
    while (next_idx < m_plan.size() && !plan_layer_laid(next_idx))
        ++next_idx;
    const WipeTowerInfo *next = next_idx < m_plan.size() ? &m_plan[next_idx] : nullptr;
    const bool                      base_solid  = (next != nullptr && layer_has_soluble_toolchange(*next)) || (first_layer && m_adhesion);
    auto purged_next = [&](size_t band) {
        auto into_band = [&](const WipeTowerInfo::ToolChange &tc) { return band_of_tool(tc.new_tool) == band; };
        return next != nullptr && (std::any_of(next->tool_changes.begin(), next->tool_changes.end(), into_band) ||
                                   std::any_of(next->local_z_tool_changes.begin(), next->local_z_tool_changes.end(), into_band));
    };
    auto fills_for = [&](int when, bool shell) {
        std::vector<BandFill> out;
        for (size_t b = 0; b < nb; ++b) {
            const bool own   = fill_after[b] == when;
            const bool rule2 = shell && fill_after[b] == -2;
            // D3 follow-up: a band above its last use is not laid (band_fill_after() never names one).
            if ((!own && !rule2) || !block_band_live(li, b))
                continue;
            const WipeTower::box_coordinates box = band_fill_box(li, b);
            if (box.lu.y() - box.ld.y() <= m_perimeter_width - WT_EPSILON)
                continue;
            out.push_back({box, base_solid || (rule2 && purged_next(b))});
        }
        return out;
    };
    // The head comes in through the first change's wall gap (merge_tcr() keeps the fill's empty one).
    // D7 review F1: a shell laid in front ends on the outer wall or the brim, outside the box the change starts in, so the
    // way in crosses the fresh wall. Retract for it, as the wall and brim loops do between their pieces (generate_path()).
    auto merge_in_front = [this](WipeTower::ToolChangeResult &front, WipeTower::ToolChangeResult &first, bool shell_in_front = false) {
        const bool  has_gap_entry = first.has_gap_entry;
        const Vec2f gap_entry     = first.gap_entry;
        const size_t tool         = size_t(front.new_tool);
        if (shell_in_front && front.end_pos != first.start_pos && tool < m_filpar.size() && m_filpar[tool].retract_length > 0.f) {
            const std::string e = Slic3r::float_to_string_decimal_point(m_filpar[tool].retract_length, 4);
            const std::string f = Slic3r::float_to_string_decimal_point(m_filpar[tool].retract_speed * 60.f, 0);
            front.gcode += "G1 E-" + e + " F" + f + "\n";
            front.gcode += "G1 X" + Slic3r::float_to_string_decimal_point(first.start_pos.x(), 3) + " Y" +
                           Slic3r::float_to_string_decimal_point(first.start_pos.y(), 3) + " F7200\n";
            front.gcode += "G1 E" + e + " F" + f + "\n";
            front.end_pos = first.start_pos;
        }
        first                     = merge_tcr(front, first, m_filpar, m_use_firmware_retraction);
        first.force_travel        = true;
        first.has_gap_entry       = has_gap_entry;
        first.gap_entry           = gap_entry;
    };

    if (nl > 0) {
        // D6, Local-Z first. The start filament fills its band's leftover before the first Local-Z change when nothing
        // purges into that band on the layer (rule 1), in front of that change.
        WipeTower::ToolChangeResult pre;
        bool                        have_pre = false;
        if (const std::vector<BandFill> fills = fills_for(-1, false); !fills.empty()) {
            pre      = finish_layer_bands(fills, false);
            have_pre = true;
        }
        // Each Local-Z change purges into its band at its cursor; a band whose last purge on the layer is this one gets
        // its own-category fill right after it (rule 1), in the same tower block.
        for (size_t k = 0; k < nl; ++k) {
            m_slow_first_wipe_row           = !first_layer && local_z[k].block_slow_first_row;
            WipeTower::ToolChangeResult tcr = emit_planned_tool_change(&local_z[k]);
            m_slow_first_wipe_row           = false;
            if (const std::vector<BandFill> fills = fills_for(int(k), false); !fills.empty()) {
                WipeTower::ToolChangeResult fill = finish_layer_bands(fills, false);
                tcr                              = merge_tcr(tcr, fill, m_filpar, m_use_firmware_retraction);
            }
            local_z_layer_result.emplace_back(std::move(tcr));
        }
        if (have_pre)
            merge_in_front(pre, local_z_layer_result[0]);

        // The wall, the brim and the rule 2 fills: after the nominal change idx (block_shell_index(), D7), or, when idx is
        // -1, by the filament the Local-Z changes leave loaded, in front of the first nominal change (or alone), where the
        // unbanded tower merges finish_layer() too.
        WipeTower::ToolChangeResult shell;
        const bool                  shell_first = idx == -1;
        if (shell_first)
            shell = finish_layer_bands(fills_for(NO_OWN_FILL, true), true);
        for (size_t k = 0; k < changes.size(); ++k) {
            m_slow_first_wipe_row           = !first_layer && changes[k].block_slow_first_row;
            WipeTower::ToolChangeResult tcr = emit_planned_tool_change(&changes[k]);
            m_slow_first_wipe_row           = false;
            const bool is_shell             = int(k) == idx;
            if (const std::vector<BandFill> fills = fills_for(int(nl + k), is_shell); is_shell || !fills.empty()) {
                WipeTower::ToolChangeResult fill = finish_layer_bands(fills, is_shell);
                tcr                              = merge_tcr(tcr, fill, m_filpar, m_use_firmware_retraction);
            }
            layer_result.emplace_back(std::move(tcr));
        }
        if (shell_first) {
            if (layer_result.empty())
                layer_result.emplace_back(std::move(shell));
            else
                merge_in_front(shell, layer_result[0], true);
        }
        return;
    }

    WipeTower::ToolChangeResult pre;
    bool                        have_pre = false;
    if (idx == -1) {
        pre      = finish_layer_bands(fills_for(-1, true), true);
        have_pre = true;
    } else if (const std::vector<BandFill> fills = fills_for(-1, false); !fills.empty()) {
        pre      = finish_layer_bands(fills, false);
        have_pre = true;
    }

    for (size_t k = 0; k < changes.size(); ++k) {
        // D5 / D8: the first row of a purge that lands on another material goes slowly (plan_block_substrates()).
        m_slow_first_wipe_row           = !first_layer && changes[k].block_slow_first_row;
        WipeTower::ToolChangeResult tcr = emit_planned_tool_change(&changes[k]);
        m_slow_first_wipe_row           = false;
        const bool shell                = int(k) == idx;
        if (const std::vector<BandFill> fills = fills_for(int(k), shell); shell || !fills.empty()) {
            WipeTower::ToolChangeResult fill = finish_layer_bands(fills, shell);
            tcr                              = merge_tcr(tcr, fill, m_filpar, m_use_firmware_retraction);
        }
        layer_result.emplace_back(std::move(tcr));
    }

    if (layer_result.empty())
        layer_result.emplace_back(std::move(pre));
    else if (have_pre)
        merge_in_front(pre, layer_result[0], idx == -1);
}

size_t WipeTower2::block_band_of_tool(size_t tool) const
{
    const auto it = std::find(m_block_categories.begin(), m_block_categories.end(), m_filpar[tool].category);
    // Every tool on a banded layer is in some change of the plan (the start tool is the first change's old one).
    assert(it != m_block_categories.end());
    return size_t(it - m_block_categories.begin());
}

bool WipeTower2::block_substrate_foreign(const WipeTowerInfo::ToolChange &tc) const
{
    // The first layer is never slowed again (it is slow already) and is never an interface: plan_block_substrates() and
    // plan_interfaces() leave it out before calling this.
    return tc.block_substrate_tool >= 0 && m_filpar[size_t(tc.block_substrate_tool)].category != m_filpar[tc.new_tool].category;
}

std::vector<int> WipeTower2::band_fill_after(const std::vector<WipeTowerInfo::ToolChange> &changes, size_t t0) const
{
    // Fill rule 1: a band's own category fills its leftover right after its last purge into it, or while loaded
    // at the start of the layer when nothing purges into it. -2: rule 2, the shell filament fills it.
    std::vector<int> fill_after(m_block_categories.size(), -2);
    for (size_t k = 0; k < changes.size(); ++k)
        fill_after[block_band_of_tool(changes[k].new_tool)] = int(k);
    if (fill_after[block_band_of_tool(t0)] == -2)
        fill_after[block_band_of_tool(t0)] = -1;
    return fill_after;
}

void WipeTower2::plan_block_substrates()
{
    const size_t nb = m_block_categories.size();
    // Each band is kept as cells along its depth, in the unturned band frame: offset o from the band's start on a
    // layer is d - o on a turned layer. A cell holds the filament the last laid layer put there, -1 before any.
    constexpr float CELL = 0.05f;
    std::vector<std::vector<int>> top(nb);
    for (size_t b = 0; b < nb; ++b)
        top[b].assign(size_t(std::ceil(m_block_depth[b] / CELL)) + 1, -1);
    auto cell_of = [&](size_t li, size_t b, float o) {
        const float t = m_block_layer_turned[li] ? m_block_depth[b] - o : o;
        return size_t(std::clamp(int(std::floor(t / CELL)), 0, int(top[b].size()) - 1));
    };

    // The start tool, as generate() takes it.
    size_t current = 0;
    for (const WipeTowerInfo &layer : m_plan) {
        if (!layer.local_z_tool_changes.empty()) {
            current = layer.local_z_tool_changes.front().old_tool;
            break;
        }
        if (!layer.tool_changes.empty()) {
            current = layer.tool_changes.front().old_tool;
            break;
        }
    }

    for (size_t li = 0; li <= m_block_last_layer && li < m_plan.size(); ++li) {
        // D6: the layer's Local-Z changes, then its nominal ones, as generate_banded_layer() lays them. A Local-Z change
        // is a full tower-layer purge like any other: it reads the band under it and leaves its filament on top.
        const std::vector<WipeTowerInfo::ToolChange *> changes = banded_changes(m_plan[li]);
        const size_t nl = m_plan[li].local_z_tool_changes.size();
        const size_t t0 = changes.empty() ? current : changes.front()->old_tool;
        if (!changes.empty())
            current = changes.back()->new_tool;
        // A layer the tower does not lay leaves the bands as they were (no sparse layers, sparse layer combination).
        if (!plan_layer_laid(li))
            continue;
        const bool               first_layer = li == m_first_layer_idx;
        const std::vector<float> &ls         = m_block_local_start[li];

        // What each wipe's first row lands on: the layer below's filament at the row's centre.
        for (size_t k = 0; k < changes.size(); ++k) {
            WipeTowerInfo::ToolChange &tc = *changes[k];
            const size_t b = block_band_of_tool(tc.new_tool);
            // Where the wipe starts, as get_all_wall_skip_points() puts its wall gap: one box whose old filament rams
            // wipes right after the ram rows, every other wipe starts its box with a whole row.
            const bool  rams = (m_semm && m_enable_filament_ramming) || m_filpar[tc.old_tool].multitool_ramming;
            const float o    = tc.block_split || !rams ? banded_first_wipe_row_y(tc, first_layer) - ls[b] - 0.5f * m_perimeter_width :
                                                         tc.block_ram_y + tc.ramming_depth - ls[b];
            // With wipe_tower_stagger_toolchange_start the wipe hops this far up before its first row, unless the change
            // is an interface. is_interface is still false here, so this is the stagger a change that is no interface
            // gets; plan_interfaces() decides on that row and switches an interface to the unstaggered one.
            // A Local-Z change is never staggered (its index in the nominal list is size_t(-1), as toolchange_Wipe() finds).
            const float stagger = stagger_offset_for(li, tc, k < nl ? size_t(-1) : k - nl);
            tc.block_substrate_flat      = top[b][cell_of(li, b, o)];
            tc.block_substrate_staggered = top[b][cell_of(li, b, o + stagger)];
            tc.block_substrate_tool      = tc.block_substrate_staggered;
            tc.block_slow_first_row      = !first_layer && block_substrate_foreign(tc);
        }

        // What this layer leaves on top, band by band: the purges (a box's beads lie in [cursor, top] from the band's
        // start, plus half a perimeter width, as banded_first_wipe_row_y() and band_fill_box() lay them) and the fills.
        std::vector<std::vector<int>> laid(nb);
        for (size_t b = 0; b < nb; ++b)
            laid[b].assign(top[b].size(), -1);
        auto lay = [&](size_t b, float o0, float o1, int tool) {
            if (o1 <= o0)
                return;
            const size_t c0 = cell_of(li, b, o0), c1 = cell_of(li, b, o1);
            for (size_t c = std::min(c0, c1); c <= std::max(c0, c1); ++c)
                laid[b][c] = tool;
        };
        for (const WipeTowerInfo::ToolChange *tc_ptr : changes) {
            const WipeTowerInfo::ToolChange &tc  = *tc_ptr;
            const size_t                     nbi = block_band_of_tool(tc.new_tool);
            if (tc.block_split) {
                const size_t ob = block_band_of_tool(tc.old_tool);
                lay(ob, tc.block_ram_y - ls[ob], tc.block_ram_y - ls[ob] + tc.ramming_depth, int(tc.old_tool));
                lay(nbi, tc.block_wipe_y - ls[nbi], tc.block_wipe_y - ls[nbi] + tc.block_wipe_depth, int(tc.new_tool));
            } else {
                // One box: the old filament's ram rows (same category), then the wipe.
                const float o = tc.block_ram_y - ls[nbi];
                lay(nbi, o + tc.ramming_depth, o + tc.required_depth, int(tc.new_tool));
                lay(nbi, o, o + tc.ramming_depth, int(tc.old_tool));
            }
        }
        const std::vector<int> fill_after = band_fill_after(banded_change_list(m_plan[li]), t0);
        const std::vector<WipeTowerInfo::ToolChange> &nominal = m_plan[li].tool_changes;
        const int idx        = block_shell_index(li); // D7, as generate_banded_layer() lays the shell
        // With idx -1 (no nominal change to a wall filament, or D7's wall filament already loaded) the shell is laid by the filament loaded when the nominal
        // changes start: t0, or what the Local-Z changes leave loaded.
        const size_t shell_tool = idx >= 0 ? nominal[size_t(idx)].new_tool : nl > 0 ? changes[nl - 1]->new_tool : t0;
        for (size_t b = 0; b < nb; ++b) {
            if (!block_band_live(li, b)) // D3 follow-up: dropped out below this layer, nothing laid
                continue;
            const WipeTower::box_coordinates box = band_fill_box(li, b);
            if (box.lu.y() - box.ld.y() <= m_perimeter_width - WT_EPSILON)
                continue;
            const size_t tool = fill_after[b] >= 0 ? changes[size_t(fill_after[b])]->new_tool : fill_after[b] == -1 ? t0 : shell_tool;
            lay(b, box.ld.y() - ls[b] - 0.5f * m_perimeter_width, box.lu.y() - ls[b] - 0.5f * m_perimeter_width, int(tool));
        }
        // The thin seams between a band's boxes and its fill take their nearest neighbour; then this layer covers the band.
        for (size_t b = 0; b < nb; ++b) {
            const std::vector<int> &src = laid[b];
            if (std::all_of(src.begin(), src.end(), [](int t) { return t < 0; }))
                continue;
            std::vector<int> l = src;
            for (size_t c = 0; c < l.size(); ++c)
                for (size_t r = 1; l[c] < 0 && r < l.size(); ++r) {
                    if (c >= r && src[c - r] >= 0)
                        l[c] = src[c - r];
                    else if (c + r < src.size() && src[c + r] >= 0)
                        l[c] = src[c + r];
                }
            top[b] = l;
        }
    }
}

bool WipeTower2::plan_layer_laid(size_t idx) const
{
    if (idx >= m_plan.size() || m_plan[idx].combined_away)
        return false;
    // As G-code export leaves layers out with no sparse layers: GCode::process_layer() asks
    // WipeTowerIntegration::is_empty_wipe_tower_gcode(), which skips every layer without a tool change, the plan's first
    // one too (#1271 review (c)).
    return !m_sparse_layers_skipped || !m_plan[idx].tool_changes.empty();
}

float WipeTower2::ramming_depth_of(size_t tool, float layer_height) const
{
    if (tool >= m_filpar.size() || !tool_ramming_enabled(tool))
        return 0.f;
    // plan_toolchange()'s ram rows.
    const float ramming_lw     = tool_line_width(tool) * m_filpar[tool].ramming_line_width_multiplicator;
    const float width          = m_wipe_tower_width - m_perimeter_width - 2 * ramming_lw;
    const float ramming_volume = m_semm ? 0.25f * std::accumulate(m_filpar[tool].ramming_speed.begin(), m_filpar[tool].ramming_speed.end(), 0.f) :
                                          m_filpar[tool].multitool_ramming_volume;
    const float length         = volume_to_length(ramming_volume, ramming_lw, layer_height);
    const float num_lines      = width > WT_EPSILON ? std::max(1.0f, std::ceil(length / width)) : 1.f;
    return num_lines * ramming_lw * m_filpar[tool].ramming_step_multiplicator * m_extra_spacing_ramming;
}

bool WipeTower2::final_purge_rams(size_t tool) const
{
    if (tool >= m_filpar.size())
        return false;
    // Print::_make_wipe_tower(): a final purge on SEMM, or on a ramming printer whose last filament rams; it rams with
    // the printer's ramming on (SEMM) or the filament's (toolchanger), as toolchange_Unload() does.
    if (m_semm)
        return m_enable_filament_ramming;
    return m_enable_filament_ramming && m_filpar[tool].multitool_ramming_config && m_filpar[tool].multitool_ramming;
}

float WipeTower2::banded_first_wipe_row_y(const WipeTowerInfo::ToolChange &tc, bool first_layer) const
{
    const float cursor          = tc.block_split ? tc.block_wipe_y : tc.block_ram_y;
    const float wipe_pw         = tool_line_width(tc.new_tool);
    const float wipe_dy         = (first_layer ? m_extra_flow : m_extra_spacing_wipe) * wipe_pw;
    const float wipe_line_width = wipe_pw * m_extra_flow;
    // Orca #15035's whole-row first row (box bottom pw / 2 + cursor + one row less half the bead pair), half a
    // perimeter width higher.
    return 0.5f * m_perimeter_width + cursor + wipe_dy - 0.5f * (wipe_pw + wipe_line_width) + 0.5f * m_perimeter_width;
}

std::vector<std::vector<WipeTower2::BlockSubstrate>> WipeTower2::material_blocks_substrates() const
{
    std::vector<std::vector<BlockSubstrate>> out;
    if (!m_blocks_active)
        return out;
    for (size_t li = 0; li <= m_block_last_layer && li < m_plan.size(); ++li) {
        std::vector<BlockSubstrate> layer;
        for (const WipeTowerInfo::ToolChange &tc : banded_change_list(m_plan[li]))
            layer.push_back({ tc.block_substrate_tool, tc.block_slow_first_row, tc.is_interface, tc.block_substrate_staggered,
                              tc.block_substrate_flat });
        out.push_back(std::move(layer));
    }
    return out;
}

std::vector<WipeTower2::MaterialBand> WipeTower2::material_bands() const
{
    std::vector<MaterialBand> out;
    if (!m_blocks_active)
        return out;
    for (size_t b = 0; b < m_block_categories.size(); ++b)
        out.push_back({m_block_categories[b], m_block_start[b] + 0.5f * m_perimeter_width,
                       m_block_start[b] + m_block_depth[b] + 0.5f * m_perimeter_width});
    return out;
}

std::vector<std::vector<WipeTower2::MaterialBand>> WipeTower2::material_bands_per_layer() const
{
    std::vector<std::vector<MaterialBand>> out;
    if (!m_blocks_active)
        return out;
    for (size_t li = 0; li < m_block_local_start.size(); ++li) {
        std::vector<MaterialBand> bands;
        for (size_t b = 0; b < m_block_categories.size(); ++b) {
            // D3 follow-up: only the bands the layer lays (a prefix of the band order).
            if (!block_band_live(li, b))
                continue;
            // The band as the writer lays it on this layer (local Y), then through the layer's shift and turn about the
            // tower centre (the writer's rotate(): y -> y + shift, then depth - y on a turned layer).
            const float shift = li < m_block_layer_shift.size() ? m_block_layer_shift[li] : 0.f;
            const float lo    = m_block_local_start[li][b] + 0.5f * m_perimeter_width + shift;
            const float hi    = lo + m_block_depth[b];
            if (m_block_layer_turned[li])
                bands.push_back({m_block_categories[b], m_wipe_tower_depth - hi, m_wipe_tower_depth - lo});
            else
                bands.push_back({m_block_categories[b], lo, hi});
        }
        out.push_back(std::move(bands));
    }
    return out;
}

std::vector<std::pair<float, float>> WipeTower2::get_z_and_depth_pairs() const
{
    std::vector<std::pair<float, float>> out = {{0.f, m_wipe_tower_depth}};
    for (size_t li = 0; li < m_plan.size(); ++li) {
        const WipeTowerInfo &wti = m_plan[li];
        assert(wti.depth < wti.depth + WT_EPSILON);
        // D3 follow-up: shrinking bands narrow the tower from one side, which this centred model cannot show: the fake
        // tower keeps the prism (the whole footprint) up to the last tool change, as it did before the bands shrank.
        const float depth = block_shrunk() && li <= m_block_last_layer ? m_block_total : wti.depth;
        if (depth < out.back().second - WT_EPSILON)
            out.emplace_back(wti.z, depth);
    }
    if (out.back().first < m_wipe_tower_height - WT_EPSILON)
        out.emplace_back(m_wipe_tower_height, 0.f);
    return out;
}

static Vec2f rotate_local_z_reserve_point(const Vec2f& pt, float tower_width, float tower_depth, float y_shift, float internal_angle_deg)
{
    Vec2f shifted = pt;
    shifted.x() -= tower_width / 2.f;
    shifted.y() += y_shift - tower_depth / 2.f;
    const double angle = internal_angle_deg * double(M_PI / 180.);
    const double c     = std::cos(angle);
    const double s     = std::sin(angle);
    return Vec2f(float(shifted.x() * c - shifted.y() * s) + tower_width / 2.f,
                 float(shifted.x() * s + shifted.y() * c) + tower_depth / 2.f);
}

std::vector<std::vector<WipeTower::box_coordinates>> WipeTower2::get_local_z_reserve_boxes() const
{
    std::vector<std::vector<WipeTower::box_coordinates>> out;
    out.reserve(m_plan.size());

    for (size_t layer_idx = 0; layer_idx < m_plan.size(); ++layer_idx) {
        const WipeTowerInfo& layer = m_plan[layer_idx];
        std::vector<WipeTower::box_coordinates> layer_boxes;
        layer_boxes.reserve(layer.local_z_reserve_slot_count);

        if (layer.local_z_reserve_slot_count > 0 && layer.local_z_reserve_slot_depth > WT_EPSILON) {
            const float y_shift = layer.depth < m_wipe_tower_depth - m_perimeter_width ?
                (m_wipe_tower_depth - layer.depth - m_perimeter_width) / 2.f : 0.f;
            const float internal_angle = (layer_idx % 2 == 0) ? 180.f : 0.f;

            for (size_t slot_idx = 0; slot_idx < layer.local_z_reserve_slot_count; ++slot_idx) {
                const float slot_start = layer.toolchanges_depth() + float(slot_idx) * layer.local_z_reserve_slot_depth;
                const float width      = std::max(0.f, m_wipe_tower_width - 2.f * m_perimeter_width);
                const float height     = std::max(0.f, layer.local_z_reserve_slot_depth - m_perimeter_width);
                if (width <= WT_EPSILON || height <= WT_EPSILON)
                    continue;

                const Vec2f ld_unrotated(m_perimeter_width, slot_start + m_perimeter_width);
                const Vec2f rd_unrotated = ld_unrotated + Vec2f(width, 0.f);
                const Vec2f ru_unrotated = ld_unrotated + Vec2f(width, height);
                const Vec2f lu_unrotated = ld_unrotated + Vec2f(0.f, height);

                const Vec2f ld = rotate_local_z_reserve_point(ld_unrotated, m_wipe_tower_width, m_wipe_tower_depth, y_shift, internal_angle);
                const Vec2f rd = rotate_local_z_reserve_point(rd_unrotated, m_wipe_tower_width, m_wipe_tower_depth, y_shift, internal_angle);
                const Vec2f ru = rotate_local_z_reserve_point(ru_unrotated, m_wipe_tower_width, m_wipe_tower_depth, y_shift, internal_angle);
                const Vec2f lu = rotate_local_z_reserve_point(lu_unrotated, m_wipe_tower_width, m_wipe_tower_depth, y_shift, internal_angle);

                const float min_x = std::min({ld.x(), rd.x(), ru.x(), lu.x()});
                const float max_x = std::max({ld.x(), rd.x(), ru.x(), lu.x()});
                const float min_y = std::min({ld.y(), rd.y(), ru.y(), lu.y()});
                const float max_y = std::max({ld.y(), rd.y(), ru.y(), lu.y()});
                // Orca #15035: in the same shifted frame as everything the writer emits.
                layer_boxes.emplace_back(Vec2f(min_x, min_y) + m_rib_offset, max_x - min_x, max_y - min_y);
            }
        }

        out.emplace_back(std::move(layer_boxes));
    }

    return out;
}

float WipeTower2::planned_rib_length(float width, float depth, float height, float extra_rib_length, bool stabilize)
{
    const float diagonal   = sqrt(depth * depth + width * width);
    float       rib_length = 0.f;
    if (stabilize) {
        // Orca #15035: like WipeTower::plan_tower_new(), extend the ribs instead of the tower when the
        // tower is smaller than the height-based stability minimum.
        const float min_depth = WipeTower::get_limit_depth_by_height(height, true);
        if (depth + EPSILON < min_depth)
            rib_length = min_depth * float(std::sqrt(2.f));
    }
    rib_length = std::max(rib_length, diagonal);
    rib_length += extra_rib_length;
    return std::max(diagonal, rib_length);
}

WipeTower2::RibShape WipeTower2::rib_shape() const
{
    RibShape shape;
    shape.width      = m_wipe_tower_width;
    shape.depth      = m_wipe_tower_depth;
    shape.rib_width  = m_rib_width;
    shape.rib_length = m_rib_length;
    shape.z          = m_z_pos;
    shape.height     = m_wipe_tower_height;
    shape.y_shift    = m_y_shift;
    shape.fillet     = m_used_fillet;
    return shape;
}

Polygon WipeTower2::generate_rib_polygon(const WipeTower::box_coordinates& wt_box) { return rib_polygon(rib_shape(), wt_box); }

Polygon WipeTower2::rib_polygon(const RibShape& shape, const WipeTower::box_coordinates& wt_box)
{
    auto get_current_layer_rib_len = [](float cur_height, float max_height, float max_len) -> float {
        return std::abs(max_height - cur_height) / max_height * max_len;
    };
    coord_t diagonal_width = scaled(shape.rib_width) / 2;
    float   a = shape.width, b = shape.depth;
    Line    line_1(Point::new_scale(Vec2f{0, 0}), Point::new_scale(Vec2f{a, b}));
    Line    line_2(Point::new_scale(Vec2f{a, 0}), Point::new_scale(Vec2f{0, b}));
    float   diagonal_extra_length = std::max(0.f, shape.rib_length - (float) unscaled(line_1.length())) / 2.f;
    diagonal_extra_length         = scaled(get_current_layer_rib_len(shape.z, shape.height, diagonal_extra_length));
    Point y_shift{0, scaled(shape.y_shift)};

    line_1.extend(double(diagonal_extra_length));
    line_2.extend(double(diagonal_extra_length));
    line_1.translate(-y_shift);
    line_2.translate(-y_shift);

    Polygon poly_1 = generate_rectange(line_1, diagonal_width);
    Polygon poly_2 = generate_rectange(line_2, diagonal_width);
    Polygon poly;
    poly.points.push_back(Point::new_scale(wt_box.ld));
    poly.points.push_back(Point::new_scale(wt_box.rd));
    poly.points.push_back(Point::new_scale(wt_box.ru));
    poly.points.push_back(Point::new_scale(wt_box.lu));

    Polygons p_1_2 = union_({poly_1, poly_2, poly});
    // Edge (material blocks, D3 follow-up): a shrunk banded layer's box is off the tower centre, but never shallower than
    // the rib floor (plan_material_blocks()), so the ribs' inner edges still meet inside it and the union has no hole.
    // Polygon            res_poly = p_1_2.front();
    // for (auto &p : res_poly.points) res.push_back(unscale(p).cast<float>());
    /*if (p_1_2.front().points.size() != 16)
        std::cout << "error " << std::endl;*/
    return p_1_2.front();
}

Polygon WipeTower2::support_rib_wall_polygon(const WipeTower::box_coordinates& wt_box, bool rib_wall)
{
    return wall_polygon(rib_shape(), wt_box, rib_wall);
}

Polygon WipeTower2::wall_polygon(const RibShape& shape, const WipeTower::box_coordinates& wt_box, bool rib_wall)
{
    Polygon wall = rib_wall ? rib_polygon(shape, wt_box) : generate_rectange_polygon(wt_box.ld, wt_box.ru);
    if (shape.fillet) {
        if (!rib_wall && shape.y_shift > EPSILON) // do nothing because the fillet will cause it to be suspended.
        {
        } else {
            wall                   = rib_wall ? rounding_polygon(wall) : wall; // rectangle_wall do nothing
            Polygon wt_box_polygon = generate_rectange_polygon(wt_box.ld, wt_box.ru);
            wall                   = union_({wall, wt_box_polygon}).front();
        }
    }
    return wall;
}

bool WipeTower2::is_rib_wall() const { return m_wall_type == int(WipeTowerWallType::wtwRib); }

Vec2f WipeTower2::get_footprint_size() const
{
    return is_rib_wall() && m_rib_footprint.x() > EPSILON ? m_rib_footprint : Vec2f(m_wipe_tower_width, m_wipe_tower_depth);
}

void WipeTower2::set_rib_offset()
{
    // Orca #15035 measures the first layer's rib wall as generate_support_rib_wall() extrudes it and
    // shifts every tower move by the result in GCode.cpp. Edge measures it up front instead, as the
    // Type1 tower does (WipeTower::set_rib_offset()), and the writers emit the shifted coordinates
    // directly: so the temperature-wait park (Orca #15144), the tower interface run-in, the Local-Z
    // reserve boxes and the final purge all live in the same frame as the printed tower without any
    // per-consumer transform.
    m_rib_offset    = Vec2f::Zero();
    m_rib_footprint = Vec2f::Zero();
    m_first_layer_wall.clear();
    if (! is_rib_wall() || m_plan.empty())
        return;

    // The state generate() sets for its first layer: that layer's z (the ribs are longest there), its
    // y shift (kept from before unless the layer is shallower than the tower) and its internal rotation.
    const WipeTowerInfo &first         = m_plan.front();
    const float          saved_z       = m_z_pos;
    const float          saved_y_shift = m_y_shift;
    m_z_pos = first.z;
    if (first.depth < m_wipe_tower_depth - m_perimeter_width)
        m_y_shift = (m_wipe_tower_depth - first.depth - m_perimeter_width) / 2.f;
    const WipeTower::box_coordinates wt_box(Vec2f(0.f, 0.f), m_wipe_tower_width, first.depth + m_perimeter_width);
    Polygon wall = support_rib_wall_polygon(wt_box, true);

    // What WipeTowerWriter2::rotate() does to the wall on that layer (before the offset, which is what
    // is being measured): the y shift, then the internal rotation about the tower centre.
    const double angle = double(m_internal_rotation + 180.f) * M_PI / 180.;
    const double c = std::cos(angle), s = std::sin(angle);
    const double half_w = 0.5 * double(m_wipe_tower_width), half_d = 0.5 * double(m_wipe_tower_depth);
    for (Point &p : wall.points) {
        const double x = unscaled(p.x()) - half_w;
        const double y = unscaled(p.y()) + double(m_y_shift) - half_d;
        p = Point(coord_t(std::round(scale_(x * c - y * s + half_w))), coord_t(std::round(scale_(x * s + y * c + half_d))));
    }
    m_z_pos   = saved_z;
    m_y_shift = saved_y_shift;

    const BoundingBox bbox = get_extents(wall);
    m_rib_offset    = Vec2f(-unscaled<float>(bbox.min.x()), -unscaled<float>(bbox.min.y()));
    m_rib_footprint = unscaled<float>(bbox.size());
    wall.translate(-bbox.min.x(), -bbox.min.y());
    m_first_layer_wall = std::move(wall);
}

// from plan_toolchange
WipeTower2::WipeTowerInfo::ToolChange WipeTower2::set_toolchange(int old_tool, int new_tool, float layer_height, float wipe_volume, bool first_layer)
{
    float ramming_volume = m_semm
        ? 0.25f * std::accumulate(m_filpar[old_tool].ramming_speed.begin(), m_filpar[old_tool].ramming_speed.end(), 0.f)
        : m_filpar[old_tool].multitool_ramming_volume;
    // FOrca 0b1f80cd22 (AGPL-3.0): ramming by old_tool, wipe by new_tool, each at its own width.
    const float new_pw = tool_line_width(size_t(new_tool));
    float line_width = tool_line_width(size_t(old_tool)) * m_filpar[old_tool].ramming_line_width_multiplicator;
    float width = m_wipe_tower_width - m_perimeter_width - 2 * line_width;
    if (std::fabs(width) < EPSILON) {
        assert(false);
        return WipeTowerInfo::ToolChange(old_tool, new_tool);
    }
    ChangeRows rows;
    rows.ramming_line_width = line_width;
    rows.ramming_volume     = ramming_volume;
    rows.ramming_step       = m_filpar[old_tool].ramming_step_multiplicator;
    rows.ramming_spacing    = m_extra_spacing_ramming;
    rows.has_ramming        = tool_ramming_enabled(old_tool); // Orca #15035: what toolchange_Unload() rams on
    rows.wipe_line_width    = new_pw;
    rows.extra_flow         = m_extra_flow;
    rows.wipe_spacing       = wipe_planning_spacing(first_layer);
    rows.wipe_volume        = wipe_volume;
    const ChangeDepth change = plan_change_depth(rows, width, layer_height);

    return WipeTowerInfo::ToolChange(old_tool, new_tool, change.ramming_depth + change.wiping_depth, change.ramming_depth,
                                     change.first_wipe_line, wipe_volume);
}

Polygon WipeTower2::generate_support_rib_wall(WipeTowerWriter2&                 writer,
                                              const WipeTower::box_coordinates& wt_box,
                                              double                            feedrate,
                                              bool                              first_layer,
                                              bool                              rib_wall,
                                              bool                              extrude_perimeter,
                                              const std::vector<Vec2f>&         skip_points,
                                              const std::vector<TowerInterface::GapPoint>& interface_gaps)
{
    float     retract_length = m_filpar[m_current_tool].retract_length;
    float     retract_speed  = m_filpar[m_current_tool].retract_speed * 60;
    Polygon   wall_polygon   = support_rib_wall_polygon(wt_box, rib_wall);
    Polylines result_wall;
    Polygon   insert_skip_polygon;
    if (!extrude_perimeter)
        return wall_polygon;

    if (!interface_gaps.empty()) {
        result_wall = TowerInterface::cut_wall_gaps(wall_polygon, combined_gaps(skip_points, interface_gaps), 2.5 * m_perimeter_width,
                                                    insert_skip_polygon);
    } else if (!skip_points.empty()) {
        result_wall = contrust_gap_for_skip_points(wall_polygon, skip_points, m_wipe_tower_width, 2.5 * m_perimeter_width,
                                                   insert_skip_polygon);
    } else {
        result_wall.push_back(to_polyline(wall_polygon));
        insert_skip_polygon = wall_polygon;
    }
    writer.generate_path(result_wall, feedrate, retract_length, retract_speed, m_used_fillet);
    // if (m_cur_layer_id == 0) {
    //     BoundingBox bbox = get_extents(result_wall);
    //     m_rib_offset     = Vec2f(-unscaled<float>(bbox.min.x()), -unscaled<float>(bbox.min.y()));
    // }

    return insert_skip_polygon;
}

// This block creates the stabilization cone.
// First define a lambda to draw the rectangle with stabilization.
Polygon WipeTower2::generate_support_cone_wall(
    WipeTowerWriter2& writer, const WipeTower::box_coordinates& wt_box, double feedrate, bool infill_cone, float spacing, const std::vector<Vec2f>& skip_points,
    const std::vector<TowerInterface::GapPoint>& interface_gaps)
{
    const auto [R, support_scale] = get_wipe_tower_cone_base(m_wipe_tower_width, m_wipe_tower_height, m_wipe_tower_depth,
                                                             m_wipe_tower_cone_angle);

    double z = m_sparse_layers_skipped ?
                   (m_current_height + m_layer_info->height) :
                   m_layer_info->z; // the former should actually work in both cases, but let's stay on the safe side (the 2.6.0 is close)

    double r      = std::tan(Geometry::deg2rad(m_wipe_tower_cone_angle / 2.f)) * (m_wipe_tower_height - z);
    Vec2f  center = (wt_box.lu + wt_box.rd) / 2.;
    double w      = wt_box.lu.y() - wt_box.ld.y();
    enum Type { Arc, Corner, ArcStart, ArcEnd };

    // First generate vector of annotated point which form the boundary.
    std::vector<std::pair<Vec2f, Type>> pts = {{wt_box.ru, Corner}};
    if (double alpha_start = std::asin((0.5 * w) / r); !std::isnan(alpha_start) && r > 0.5 * w + 0.01) {
        for (double alpha = alpha_start; alpha < M_PI - alpha_start + 0.001; alpha += (M_PI - 2 * alpha_start) / 40.)
            pts.emplace_back(Vec2f(center.x() + r * std::cos(alpha) / support_scale, center.y() + r * std::sin(alpha)),
                             alpha == alpha_start ? ArcStart : Arc);
        pts.back().second = ArcEnd;
    }
    pts.emplace_back(wt_box.lu, Corner);
    pts.emplace_back(wt_box.ld, Corner);
    for (int i = int(pts.size()) - 3; i > 0; --i)
        pts.emplace_back(Vec2f(pts[i].first.x(), 2 * center.y() - pts[i].first.y()), i == int(pts.size()) - 3 ? ArcStart :
                                                                                     i == 1                   ? ArcEnd :
                                                                                                                Arc);
    pts.emplace_back(wt_box.rd, Corner);

    // Create a Polygon from the points.
    Polygon poly;
    for (const auto& [pt, tag] : pts)
        poly.points.push_back(Point::new_scale(pt));

    // Prepare polygons to be filled by infill.
    Polylines polylines;
    if (infill_cone && m_wipe_tower_width > 2 * spacing && m_wipe_tower_depth > 2 * spacing) {
        ExPolygons infill_areas;
        ExPolygon  wt_contour(poly);
        Polygon    wt_rectangle(
            Points{Point::new_scale(wt_box.ld), Point::new_scale(wt_box.rd), Point::new_scale(wt_box.ru), Point::new_scale(wt_box.lu)});
        wt_rectangle = offset(wt_rectangle, scale_(-spacing / 2.)).front();
        wt_contour   = offset_ex(wt_contour, scale_(-spacing / 2.)).front();
        infill_areas = diff_ex(wt_contour, wt_rectangle);
        if (infill_areas.size() == 2) {
            ExPolygon& bottom_expoly = infill_areas.front().contour.points.front().y() < infill_areas.back().contour.points.front().y() ?
                                           infill_areas[0] :
                                           infill_areas[1];
            std::unique_ptr<Fill> filler(Fill::new_from_type(ipMonotonicLine));
            filler->angle   = Geometry::deg2rad(45.f);
            filler->spacing = spacing;
            FillParams params;
            params.density = 1.f;
            Surface surface(stBottom, bottom_expoly);
            filler->bounding_box = get_extents(bottom_expoly);
            polylines            = filler->fill_surface(&surface, params);
            if (!polylines.empty()) {
                if (polylines.front().points.front().x() > polylines.back().points.back().x()) {
                    std::reverse(polylines.begin(), polylines.end());
                    for (Polyline& p : polylines)
                        p.reverse();
                }
            }
        }
    }

    // Build result polylines: wall (with gap if requested) + infill
    Polylines result_wall;
    Polygon   insert_skip_polygon;

    if (!interface_gaps.empty()) {
        result_wall = TowerInterface::cut_wall_gaps(poly, combined_gaps(skip_points, interface_gaps), 2.5 * m_perimeter_width,
                                                    insert_skip_polygon);
    } else if (!skip_points.empty()) {
        result_wall = contrust_gap_for_skip_points(poly, skip_points, m_wipe_tower_width,
                                                   2.5 * m_perimeter_width, insert_skip_polygon);
    } else {
        result_wall.push_back(to_polyline(poly));
        insert_skip_polygon = poly;
    }

    // First layer cone infill (direct + mirrored = same behavior as two extrusions in original code)
    if (infill_cone && !polylines.empty()) {
        result_wall.insert(result_wall.end(), polylines.begin(), polylines.end());
        for (const Polyline& line : polylines) {
            Polyline mirrored;
            for (const Point& p : line.points)
                mirrored.points.push_back(
                    Point::new_scale(center - (unscale(p).cast<float>() - center)));
            result_wall.push_back(mirrored);
        }
    }

    float retract_length = m_filpar[m_current_tool].retract_length;
    float retract_speed  = m_filpar[m_current_tool].retract_speed * 60;
    writer.generate_path(result_wall, feedrate, retract_length, retract_speed, m_used_fillet);

    return insert_skip_polygon;
}
} // namespace Slic3r
