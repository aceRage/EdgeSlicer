#include "PerimeterGenerator.hpp"
#include "AABBTreeLines.hpp"
#include "Algorithm/RegionExpansion.hpp"
#include "BridgeDetector.hpp"
#include "ClipperUtils.hpp"
#include "ClipperZUtils.hpp"
#include "ExtrusionEntity.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "Feature/FuzzySkin/FuzzySkin.hpp"
#include "PrintConfig.hpp"
#include "ShortestPath.hpp"
#include "VariableWidth.hpp"
#include "Arachne/WallToolPaths.hpp"
#include "FineDetail.hpp"
#include "ThinFeatures.hpp"
#include "Geometry/ConvexHull.hpp"
#include "ExPolygonCollection.hpp"
#include "Geometry.hpp"
#include "Line.hpp"
#include <algorithm>
#include <cmath>
#include <cassert>
#include <functional>
#include <limits>
#include <map>
#include <unordered_set>
#include <thread>
#include "libslic3r/AABBTreeLines.hpp"
#include "Print.hpp"
static const int overhang_sampling_number = 6;
static const double narrow_loop_length_threshold = 10;
//BBS: when the width of expolygon is smaller than
//ext_perimeter_width + ext_perimeter_spacing  * (1 - SMALLER_EXT_INSET_OVERLAP_TOLERANCE),
//we think it's small detail area and will generate smaller line width for it
static constexpr double SMALLER_EXT_INSET_OVERLAP_TOLERANCE = 0.22;

namespace Slic3r {
    
using namespace Slic3r::Feature::FuzzySkin;

// Hierarchy of perimeters.
class PerimeterGeneratorLoop {
public:
    // Polygon of this contour.
    Polygon                             polygon;
    // Is it a contour or a hole?
    bool                                is_contour;
    // BBS: is perimeter using smaller width
    bool is_smaller_width_perimeter;
    // Depth in the hierarchy. External perimeter has depth = 0. An external perimeter could be both a contour and a hole.
    unsigned short                      depth;
    // Children contour, may be both CCW and CW oriented (outer contours or holes).
    std::vector<PerimeterGeneratorLoop> children;
    // Bambu Studio 2.9.1: a wall of a circle offset by the auto circle compensation (Surface flags).
    bool                                need_circle_compensation = false;
    
    PerimeterGeneratorLoop(const Polygon &polygon, unsigned short depth, bool is_contour, bool is_small_width_perimeter = false, bool need_circle_compensation_ = false) :
        polygon(polygon), is_contour(is_contour), is_smaller_width_perimeter(is_small_width_perimeter), depth(depth), need_circle_compensation(need_circle_compensation_) {}
    // External perimeter. It may be CCW or CW oriented (outer contour or hole contour).
    bool is_external() const { return this->depth == 0; }
    // An island, which may have holes, but it does not have another internal island.
    bool is_internal_contour() const;
};

using PerimeterGeneratorLoops = std::vector<PerimeterGeneratorLoop>;

template<class _T>
static bool detect_steep_overhang(const PrintRegionConfig *config,
                                  bool                     is_contour,
                                  const BoundingBox       &extrusion_bboxs,
                                  double                   extrusion_width,
                                  const _T                 extrusion,
                                  const ExPolygons        *lower_slices,
                                  bool                    &steep_overhang_contour,
                                  bool                    &steep_overhang_hole)
{
    double threshold = config->overhang_reverse_threshold.get_abs_value(extrusion_width);
    // Special case: reverse on every even (from GUI POV) layer
    if (threshold < EPSILON) {
        if (is_contour) {
            steep_overhang_contour = true;
        } else {
            steep_overhang_hole = true;
        }

        return true;
    }

    Polygons lower_slcier_chopped = ClipperUtils::clip_clipper_polygons_with_subject_bbox(*lower_slices, extrusion_bboxs, true);

    // All we need to check is whether we have lines outside `threshold`
    double off = threshold - 0.5 * extrusion_width;

    auto limiton_polygons = offset(lower_slcier_chopped, float(scale_(off)));

    auto remain_polylines = diff_pl(extrusion, limiton_polygons);
    if (!remain_polylines.empty()) {
        if (is_contour) {
            steep_overhang_contour = true;
        } else {
            steep_overhang_hole = true;
        }

        return true;
    }

    return false;
}

// Ultra (over-support walls): the part of this layer's over-support region that a wall may
// actually claim, for the overhang polylines of one loop.
//
// PrintObject::build_over_support_below() has already answered "will the generator put support
// here at all" (feature on, has_support, a non-zero top Z gap, an auto type that carries its
// overhangs or the user's enforcers, minus the blockers). What it cannot answer per-region is the
// second half of PrintObject::remove_bridges_from_contacts: a STRAIGHT overhang segment that is
// anchored in the lower layer at both ends and is short enough to bridge gets no support under it,
// because the tree generators (classic and organic alike, Orca #11295) cut exactly those areas out
// of their contacts whenever max_bridge_length > 0 (TreeSupport.cpp). The normal generator drops
// every bridge, length unmeasured, under bridge_no_support - there the auto pass stands down and only
// enforcers can still claim a wall, with a zero length here, so this returns early; see
// PrintObject::over_support_settings(), which is what over_support_max_bridge_length encodes. Such
// a segment must stay an overhang wall, so it is subtracted here, the same way and with the same
// offsets the generator subtracts it.
//
// Note both call sites of remove_bridges_from_contacts pass break_bridge = false, so a segment
// LONGER than max_bridge_length is not cut out and therefore does get support - it stays claimable.
// docs/superpowers/specs/2026-09-05-over-support-surfaces.md
Polygons PerimeterGenerator::over_support_region(const Polylines &overhangs, const BoundingBox &bbox) const
{
    Polygons region = ClipperUtils::clip_clipper_polygons_with_subject_bbox(*this->over_support_below, bbox);
    if (region.empty() || this->over_support_max_bridge_length <= 0 || overhangs.empty())
        return region;

    // Extrusion width accounts for the roundings of the extrudates, same as the generator's `fw`.
    const float  fw      = float(this->ext_perimeter_flow.scaled_width());
    const float  w       = float(std::max(this->overhang_flow.scaled_width(), this->overhang_flow.scaled_spacing()));
    const double max_len = double(this->over_support_max_bridge_length) + 10.;

    Polygons bridges;
    for (const Polyline &src : overhangs) {
        if (src.size() < 2 || ! src.is_straight())
            continue;
        Polyline polyline = src;
        polyline.extend_start(fw);
        polyline.extend_end(fw);
        if (polyline.length() > max_len)
            // break_bridge == false at every call site: a long segment is not removed from the
            // contacts, so support is there and this segment may stay a wall over support.
            continue;
        // Is the straight perimeter segment supported at both sides?
        const Point pts[2]       = { polyline.first_point(), polyline.last_point() };
        bool        supported[2] = { false, false };
        for (const ExPolygon &ex : *this->lower_slices) {
            if (supported[0] && supported[1])
                break;
            for (int j = 0; j < 2; ++ j)
                if (! supported[j] && ex.contains(pts[j]))
                    supported[j] = true;
        }
        if (supported[0] && supported[1])
            // Offset a polyline into a thick line, exactly as remove_bridges_from_contacts does.
            polygons_append(bridges, offset(polyline, 0.5f * w + 10.f));
    }
    if (bridges.empty())
        return region;
    return diff(region, union_(bridges));
}

// Ultra: offset layers - odd walls print raised by half a layer height; the first offset layer
// over-extrudes to bond down onto the flat layer below, and the second-to-last under-extrudes with
// no raise so the flat top layers close cleanly. Both wall generators call this one function, so
// classic and Arachne write exactly the same two fields for the same layer.
// docs/superpowers/specs/2026-09-06-offset-layers-classic.md
static bool offset_layers_apply(const PerimeterGenerator &perimeter_generator, ExtrusionPath &cur_path)
{
    bool was_offset = false;
    if (perimeter_generator.layer_id == 1 && perimeter_generator.number_of_layers >= 4) {
        cur_path.extrusion_multiplier = 1.5f;
        was_offset = true;
    } else if (perimeter_generator.layer_id == int(perimeter_generator.number_of_layers) - 2 &&
               perimeter_generator.number_of_layers >= 4) {
        cur_path.extrusion_multiplier = 0.5f;
        was_offset = true;
    }
    if (perimeter_generator.layer_id != int(perimeter_generator.number_of_layers) - 2 &&
        perimeter_generator.number_of_layers >= 4) {
        cur_path.z_offset = 0.5f;
        was_offset = true;
    }
    return was_offset;
}

static ExtrusionEntityCollection traverse_loops(const PerimeterGenerator &perimeter_generator, const PerimeterGeneratorLoops &loops, ThickPolylines &thin_walls,
    bool &steep_overhang_contour, bool &steep_overhang_hole)
{
    // loops is an arrayref of ::Loop objects
    // turn each one into an ExtrusionLoop object
    ExtrusionEntityCollection   coll;
    
    // Detect steep overhangs
    bool overhangs_reverse = perimeter_generator.config->overhang_reverse &&
                             perimeter_generator.layer_id % 2 == 1; // Only calculate overhang degree on even (from GUI POV) layers

    for (const PerimeterGeneratorLoop &loop : loops) {
        bool is_external = loop.is_external();
        bool is_small_width = loop.is_smaller_width_perimeter;
        
        ExtrusionRole role;
        ExtrusionLoopRole loop_role;
        role = is_external ? erExternalPerimeter : erPerimeter;
        if (loop.is_internal_contour()) {
            // Note that we set loop role to ContourInternalPerimeter
            // also when loop is both internal and external (i.e.
            // there's only one contour loop).
            loop_role = elrInternal;
        } else {
            loop_role = loop.is_contour? elrDefault : elrHole;
        }

        // BBS: get lower polygons series, width, mm3_per_mm
        const std::vector<Polygons> *lower_polygons_series;
        double extrusion_mm3_per_mm;
        double extrusion_width;
        if (is_external) {
            if (is_small_width) {
                //BBS: smaller width external perimeter
                lower_polygons_series = &perimeter_generator.m_smaller_external_lower_polygons_series;
                extrusion_mm3_per_mm = perimeter_generator.smaller_width_ext_mm3_per_mm();
                extrusion_width = perimeter_generator.smaller_ext_perimeter_flow.width();
            } else {
                //BBS: normal external perimeter
                lower_polygons_series = &perimeter_generator.m_external_lower_polygons_series;
                extrusion_mm3_per_mm = perimeter_generator.ext_mm3_per_mm();
                extrusion_width = perimeter_generator.ext_perimeter_flow.width();
            }
        } else {
            //BBS: normal perimeter
            lower_polygons_series = &perimeter_generator.m_lower_polygons_series;
            extrusion_mm3_per_mm = perimeter_generator.mm3_per_mm();
            extrusion_width = perimeter_generator.perimeter_flow.width();
        }

        // Apply fuzzy skin if it is enabled for at least some part of the polygon.
        const Polygon polygon = apply_fuzzy_skin(loop.polygon, perimeter_generator, loop.depth, loop.is_contour);

        ExtrusionPaths paths;
        if (perimeter_generator.config->detect_overhang_wall && perimeter_generator.layer_id > perimeter_generator.object_config->raft_layers) {
            // detect overhanging/bridging perimeters

            // get non 100% overhang paths by intersecting this loop with the grown lower slices
            // prepare grown lower layer slices for overhang detection
            BoundingBox bbox(polygon.points);
            bbox.offset(SCALED_EPSILON);

            // Always reverse extrusion if use fuzzy skin: https://github.com/SoftFever/OrcaSlicer/pull/2413#issuecomment-1769735357
            if (overhangs_reverse && perimeter_generator.has_fuzzy_skin) {
                if (loop.is_contour) {
                    steep_overhang_contour = true;
                } else if (perimeter_generator.has_fuzzy_hole) {
                    steep_overhang_hole = true;
                }
            }
            // Detect steep overhang
            // Skip the check if we already found steep overhangs
            bool found_steep_overhang = (loop.is_contour && steep_overhang_contour) || (!loop.is_contour && steep_overhang_hole);
            if (overhangs_reverse && !found_steep_overhang) {
                detect_steep_overhang(perimeter_generator.config, loop.is_contour, bbox, extrusion_width, Polygons{polygon}, perimeter_generator.lower_slices,
                                      steep_overhang_contour, steep_overhang_hole);
            }

            Polylines remain_polines;

            Polygons lower_polygons_series_clipped = ClipperUtils::clip_clipper_polygons_with_subject_bbox(lower_polygons_series->back(), bbox);

            Polylines inside_polines = intersection_pl({polygon}, lower_polygons_series_clipped);


            remain_polines = diff_pl({polygon}, lower_polygons_series_clipped);

            // Ultra (over-support walls): take the part of the overhang that lands on support out
            // of the overhang before anything else looks at it. It is a wall, not a bridge: normal
            // perimeter flow and width, its own role, and GCode gives it over_support_flow and the
            // outer wall speed. Nothing here runs when the feature is off (over_support_active()
            // is false), so the off-mode paths below are byte-for-byte the ones that shipped.
            // docs/superpowers/specs/2026-09-05-over-support-surfaces.md
            Polylines over_support_polines;
            if (perimeter_generator.over_support_active() && ! remain_polines.empty()) {
                const Polygons over_region = perimeter_generator.over_support_region(remain_polines, bbox);
                if (! over_region.empty()) {
                    over_support_polines = intersection_pl(remain_polines, over_region);
                    if (! over_support_polines.empty())
                        remain_polines = diff_pl(remain_polines, over_region);
                }
            }

            if (!inside_polines.empty())
                extrusion_paths_append(
                    paths,
                    std::move(inside_polines),
                    role,
                    extrusion_mm3_per_mm,
                    extrusion_width,
                    (float)perimeter_generator.layer_height);
            
            // get 100% overhang paths by checking what parts of this loop fall
            // outside the grown lower slices (thus where the distance between
            // the loop centerline and original lower slices is >= half nozzle diameter
            if (remain_polines.size() != 0) {
                extrusion_paths_append(paths, std::move(remain_polines),
                                       erOverhangPerimeter, perimeter_generator.mm3_per_mm_overhang(),
                                       perimeter_generator.overhang_flow.width(),
                                       perimeter_generator.overhang_flow.height());
            }

            // Ultra (over-support walls): the loop's OWN flow (external or internal), not the
            // bridging flow - that is the whole point, this segment has to look like the wall it
            // continues.
            if (! over_support_polines.empty()) {
                extrusion_paths_append(paths, std::move(over_support_polines),
                                       erOverSupportPerimeter,
                                       extrusion_mm3_per_mm,
                                       extrusion_width,
                                       (float)perimeter_generator.layer_height);
            }

            // Reapply the nearest point search for starting point.
            // We allow polyline reversal because Clipper may have randomly reversed polylines during clipping.
            if(paths.empty()) continue;
            // Edge: a closed loop; one that the greedy chain leaves with a gap is put back together.
            chain_and_reorder_closed_loop_paths(paths, &paths.front().first_point());
        } else {
            if (overhangs_reverse && perimeter_generator.layer_id > perimeter_generator.object_config->raft_layers) {
                // Always reverse if detect overhang wall is not enabled
                steep_overhang_contour = true;
                steep_overhang_hole    = true;
            }

            ExtrusionPath path(role);
            //BBS.
            path.polyline = polygon.split_at_first_point();
            path.mm3_per_mm = extrusion_mm3_per_mm;
            path.width = extrusion_width;
            path.height     = (float)perimeter_generator.layer_height;
            paths.emplace_back(std::move(path));
        }

        // Ultra: offset layers - depth 0 is the outer wall, so "odd depth" is exactly the set of
        // walls Arachne raises by odd inset_idx. Applied to the flat path list so every path of the
        // loop inherits it, and guarded so that with the feature off not a line of this runs and the
        // classic generator is byte-for-byte the one that shipped. Thin walls and gap fill are
        // appended elsewhere with no wall index and stay flat, which is the point.
        if (perimeter_generator.config->offset_layers && (loop.depth % 2) == 1) {
            const int inset_idx = int(loop.depth);
            for (ExtrusionPath &path : paths) {
                path.inset_idx = inset_idx;
                offset_layers_apply(perimeter_generator, path);
            }
        }

        ExtrusionLoop extrusion_loop(std::move(paths), loop_role);
        // Bambu Studio 2.9.1 (PerimeterGenerator.cpp:296).
        extrusion_loop.circle_compensation = loop.need_circle_compensation;
        coll.append(std::move(extrusion_loop));
    }
    
    // Append thin walls to the nearest-neighbor search (only for first iteration)
    if (! thin_walls.empty()) {
        // Orca: apply fuzzy skin to thin walls as well
        // Edge: only when some region fuzzes contours, so a print without fuzzy skin keeps its thin walls untouched
        // (the round trip below would otherwise re-derive their widths).
        if (perimeter_generator.has_fuzzy_skin) {
            for (auto& thin_wall : thin_walls) {
                if (thin_wall.points.size() < 2 || thin_wall.width.size() != 2 * (thin_wall.points.size() - 1))
                    continue;
                // First, we convert the ThickPolyline into Arachne::ExtrusionLine so we could reuse our existing fuzzy code.
                // ThickPolyline::width holds a start and an end width per segment; a junction takes the width the segment
                // ending at it ends with (the first junction the first segment's start width).
                Arachne::ExtrusionLine el(0, true);
                el.junctions.reserve(thin_wall.points.size());
                for (size_t i = 0; i < thin_wall.points.size(); ++i) {
                    const coordf_t w = i == 0 ? thin_wall.width.front() : thin_wall.width[2 * i - 1];
                    el.junctions.emplace_back(thin_wall.points[i], coord_t(w), 0);
                }

                // Then we fuzzy it
                apply_fuzzy_skin(&el, perimeter_generator, true, thin_wall.is_closed());

                // Then convert the result back to ThickPolyline
                const std::pair<bool, bool> endpoints = thin_wall.endpoints;
                thin_wall           = Arachne::to_thick_polyline(el);
                thin_wall.endpoints = endpoints;
            }
        }

        variable_width(thin_walls, erExternalPerimeter, perimeter_generator.ext_perimeter_flow, coll.entities);
        thin_walls.clear();
    }
    
    // Traverse children and build the final collection.
	Point zero_point(0, 0);
	std::vector<std::pair<size_t, bool>> chain = chain_extrusion_entities(coll.entities, &zero_point);
    ExtrusionEntityCollection out;
    for (const std::pair<size_t, bool> &idx : chain) {
		assert(coll.entities[idx.first] != nullptr);
        if (idx.first >= loops.size()) {
            // This is a thin wall.
			out.entities.reserve(out.entities.size() + 1);
            out.entities.emplace_back(coll.entities[idx.first]);
			coll.entities[idx.first] = nullptr;
            if (idx.second)
				out.entities.back()->reverse();
        } else {
            const PerimeterGeneratorLoop &loop = loops[idx.first];
            assert(thin_walls.empty());
            ExtrusionEntityCollection children = traverse_loops(perimeter_generator, loop.children, thin_walls, steep_overhang_contour, steep_overhang_hole);
            out.entities.reserve(out.entities.size() + children.entities.size() + 1);
            ExtrusionLoop *eloop = static_cast<ExtrusionLoop*>(coll.entities[idx.first]);
            coll.entities[idx.first] = nullptr;

            eloop->make_counter_clockwise();
            eloop->inset_idx = loop.depth;
            if (loop.is_contour) {
                out.append(std::move(children.entities));
                out.entities.emplace_back(eloop);
            } else {
                out.entities.emplace_back(eloop);
                out.append(std::move(children.entities));
            }
        }
    }
    return out;
}

static ClipperZUtils::ZPaths clip_extrusion(const ClipperZUtils::ZPath& subject, const ClipperZUtils::ZPaths& clip, ClipType clipType)
{
    auto zfill = [](const ClipperZUtils::ZPoint& e1bot, const ClipperZUtils::ZPoint& e1top, const ClipperZUtils::ZPoint& e2bot,
        const ClipperZUtils::ZPoint& e2top, ClipperZUtils::ZPoint& pt) {
            ClipperZUtils::ZPoint start = e1bot;
            ClipperZUtils::ZPoint end = e1top;

            if (start.z() <= 0 && end.z() <= 0) {
                start = e2bot;
                end = e2top;
            }

            assert(start.z() >= 0 && end.z() >= 0);

            // Interpolate extrusion line width.
            double length_sqr = (end - start).cast<double>().squaredNorm();
            double dist_sqr = (pt - start).cast<double>().squaredNorm();
            double t = std::sqrt(dist_sqr / length_sqr);

            pt.z() = start.z() + coord_t((end.z() - start.z()) * t);
        };

    ClipperZUtils::ZPaths clipped_paths = ClipperZUtils::clip_zpaths(clipType, ClipperZUtils::ZPaths{ subject }, true, clip, zfill);

    // Clipped path could contain vertices from the clip with a Z coordinate equal to zero.
    // For those vertices, we must assign value based on the subject.
    // This happens only in sporadic cases.
    for (ClipperZUtils::ZPath& path : clipped_paths)
        for (ClipperZUtils::ZPoint& c_pt : path)
            if (c_pt.z() == 0) {
                // Now we must find the corresponding line on with this point is located and compute line width (Z coordinate).
                if (subject.size() <= 2)
                    continue;

                const Point pt(c_pt.x(), c_pt.y());
                Point       projected_pt_min;
                auto        it_min = subject.begin();
                auto        dist_sqr_min = std::numeric_limits<double>::max();
                Point       prev(subject.front().x(), subject.front().y());
                for (auto it = std::next(subject.begin()); it != subject.end(); ++it) {
                    Point curr(it->x(), it->y());
                    Point projected_pt = pt.projection_onto(Line(prev, curr));
                    if (double dist_sqr = (projected_pt - pt).cast<double>().squaredNorm(); dist_sqr < dist_sqr_min) {
                        dist_sqr_min = dist_sqr;
                        projected_pt_min = projected_pt;
                        it_min = std::prev(it);
                    }
                    prev = curr;
                }

                assert(dist_sqr_min <= SCALED_EPSILON);
                assert(std::next(it_min) != subject.end());

                const Point  pt_a(it_min->x(), it_min->y());
                const Point  pt_b(std::next(it_min)->x(), std::next(it_min)->y());
                const double line_len = (pt_b - pt_a).cast<double>().norm();
                const double dist = (projected_pt_min - pt_a).cast<double>().norm();
                c_pt.z() = coord_t(double(it_min->z()) + (dist / line_len) * double(std::next(it_min)->z() - it_min->z()));
            }

    assert([&clipped_paths = std::as_const(clipped_paths)]() -> bool {
        for (const ClipperZUtils::ZPath& path : clipped_paths)
            for (const ClipperZUtils::ZPoint& pt : path)
                if (pt.z() <= 0)
                    return false;
        return true;
    }());

    return clipped_paths;
}

static double clipper_z_path_length(const ClipperZUtils::ZPath &path)
{
    double len = 0.;
    for (size_t i = 1; i < path.size(); ++ i)
        len += (Vec2d(double(path[i].x()), double(path[i].y())) - Vec2d(double(path[i - 1].x()), double(path[i - 1].y()))).norm();
    return len;
}

struct PerimeterGeneratorArachneExtrusion
{
    Arachne::ExtrusionLine* extrusion = nullptr;
    // Indicates if closed ExtrusionLine is a contour or a hole. Used it only when ExtrusionLine is a closed loop.
    bool is_contour = false;
};

// Bambu Studio 2.9.1 flags Arachne walls through the skeletal trapezoidation (WallToolPaths::
// EnableHoleCompensation, ExtrusionJunction flags). Edge adaptation: the closed walls are matched to the
// compensated contour and holes of the surface by centroid instead, as the classic generator does, with a
// looser tolerance for the variable-width lines. Contour walls follow the contour flag, hole walls a
// compensated hole with the same centre.
static void flag_arachne_circle_compensation(ExtrusionEntityCollection &coll, const Surface &surface, bool contour_ok)
{
    const bool contour_flag = contour_ok && surface.counter_circle_compensation;
    std::vector<Point> hole_centers;
    for (int hole_idx : surface.holes_circle_compensation)
        if (hole_idx >= 0 && size_t(hole_idx) < surface.expolygon.holes.size())
            hole_centers.emplace_back(surface.expolygon.holes[hole_idx].centroid());
    if (!contour_flag && hole_centers.empty())
        return;
    const Point  contour_center = surface.expolygon.contour.centroid();
    const double tolerance      = scale_(0.05);
    std::function<void(ExtrusionEntityCollection &)> visit = [&](ExtrusionEntityCollection &c_coll) {
        for (ExtrusionEntity *ee : c_coll.entities) {
            if (auto *sub = dynamic_cast<ExtrusionEntityCollection *>(ee)) {
                visit(*sub);
                continue;
            }
            auto *loop = dynamic_cast<ExtrusionLoop *>(ee);
            if (loop == nullptr || loop->paths.empty())
                continue;
            const Point c = loop->polygon().centroid();
            if (loop->loop_role() & elrHole)
                loop->circle_compensation = std::any_of(hole_centers.begin(), hole_centers.end(),
                                                        [&c, tolerance](const Point &h) { return (h - c).cast<double>().norm() < tolerance; });
            else
                loop->circle_compensation = contour_flag && (contour_center - c).cast<double>().norm() < tolerance;
        }
    };
    visit(coll);
}

static ExtrusionEntityCollection traverse_extrusions(const PerimeterGenerator& perimeter_generator, std::vector<PerimeterGeneratorArachneExtrusion>& pg_extrusions,
    bool &steep_overhang_contour, bool &steep_overhang_hole)
{
    // Detect steep overhangs
    bool overhangs_reverse = perimeter_generator.config->overhang_reverse &&
                             perimeter_generator.layer_id % 2 == 1;  // Only calculate overhang degree on even (from GUI POV) layers

    ExtrusionEntityCollection extrusion_coll;
    for (PerimeterGeneratorArachneExtrusion& pg_extrusion : pg_extrusions) {
        Arachne::ExtrusionLine* extrusion = pg_extrusion.extrusion;
        if (extrusion->empty())
            continue;

        const bool    is_external = extrusion->inset_idx == 0;
        ExtrusionRole role = is_external ? erExternalPerimeter : erPerimeter;

        const bool  is_contour = !extrusion->is_closed || pg_extrusion.is_contour;
        apply_fuzzy_skin(extrusion, perimeter_generator, is_contour, extrusion->is_closed);

        ExtrusionPaths paths;
        // detect overhanging/bridging perimeters
        if (perimeter_generator.config->detect_overhang_wall && perimeter_generator.layer_id > perimeter_generator.object_config->raft_layers) {
            ClipperZUtils::ZPath extrusion_path;
            extrusion_path.reserve(extrusion->size());
            BoundingBox extrusion_path_bbox;
            for (const Arachne::ExtrusionJunction &ej : extrusion->junctions) {
                extrusion_path.emplace_back(ej.p.x(), ej.p.y(), ej.w);
                extrusion_path_bbox.merge(Point(ej.p.x(), ej.p.y()));
            }

            ClipperZUtils::ZPaths lower_slices_paths;
            {
                lower_slices_paths.reserve(perimeter_generator.lower_slices_polygons().size());
                Points clipped;
                extrusion_path_bbox.offset(SCALED_EPSILON);
                for (const Polygon &poly : perimeter_generator.lower_slices_polygons()) {
                    clipped.clear();
                    ClipperUtils::clip_clipper_polygon_with_subject_bbox(poly.points, extrusion_path_bbox, clipped);
                    if (!clipped.empty()) {
                        lower_slices_paths.emplace_back();
                        ClipperZUtils::ZPath &out = lower_slices_paths.back();
                        out.reserve(clipped.size());
                        for (const Point &pt : clipped)
                          out.emplace_back(pt.x(), pt.y(), 0);
                    }
                }
            }

            // Ultra (over-support walls): the part of this loop's overhang that lands on support.
            // Built here, before the overhang is emitted, so that the overhang role never sees it:
            // over_support_clip_paths is the claimable region and non_overhang_clip_paths is what
            // must be taken away from the overhang. Empty (and skipped entirely) when the feature
            // is off, so the two appends below stay the ones that shipped.
            // docs/superpowers/specs/2026-09-05-over-support-surfaces.md
            ClipperZUtils::ZPaths over_support_clip_paths;
            ClipperZUtils::ZPaths non_overhang_clip_paths;
            if (perimeter_generator.over_support_active()) {
                Polyline loop_polyline;
                loop_polyline.points.reserve(extrusion_path.size() + 1);
                for (const ClipperZUtils::ZPoint &p : extrusion_path)
                    loop_polyline.points.emplace_back(coord_t(p.x()), coord_t(p.y()));
                // Close the loop before diffing, so a segment crossing the seam is one segment for
                // the bridge test rather than two - the classic path diffs a closed Polygon and
                // this has to answer the same question.
                if (extrusion->is_closed && loop_polyline.points.size() > 2 &&
                    loop_polyline.points.front() != loop_polyline.points.back())
                    loop_polyline.points.emplace_back(loop_polyline.points.front());
                const Polygons lower_clipped = ClipperUtils::clip_clipper_polygons_with_subject_bbox(
                    perimeter_generator.lower_slices_polygons(), extrusion_path_bbox);
                const Polylines overhangs = diff_pl(Polylines{ loop_polyline }, lower_clipped);
                Polygons over_region = perimeter_generator.over_support_region(overhangs, extrusion_path_bbox);
                // Only the overhanging part of the region is a wall over support; the rest of the
                // loop already sits on the layer below and keeps its normal role.
                if (! over_region.empty())
                    over_region = diff(over_region, lower_clipped);
                if (! over_region.empty()) {
                    over_support_clip_paths.reserve(over_region.size());
                    for (const Polygon &poly : over_region) {
                        if (poly.points.empty())
                            continue;
                        over_support_clip_paths.emplace_back();
                        ClipperZUtils::ZPath &out = over_support_clip_paths.back();
                        out.reserve(poly.points.size());
                        for (const Point &pt : poly.points)
                            out.emplace_back(pt.x(), pt.y(), 0);
                    }
                    // The overhang is everything outside the lower slices AND outside the
                    // over-support region: the two sets are disjoint by construction, so
                    // concatenating them is their union under the non-zero fill rule.
                    non_overhang_clip_paths = lower_slices_paths;
                    append(non_overhang_clip_paths, over_support_clip_paths);
                }
            }

            // get non-overhang paths by intersecting this loop with the grown lower slices
            extrusion_paths_append(paths, clip_extrusion(extrusion_path, lower_slices_paths, ctIntersection), role,
                                   is_external ? perimeter_generator.ext_perimeter_flow : perimeter_generator.perimeter_flow);

            // Always reverse extrusion if use fuzzy skin: https://github.com/SoftFever/OrcaSlicer/pull/2413#issuecomment-1769735357
            if (overhangs_reverse && perimeter_generator.has_fuzzy_skin) {
                if (pg_extrusion.is_contour) {
                    steep_overhang_contour = true;
                } else if (perimeter_generator.has_fuzzy_hole) {
                    steep_overhang_hole = true;
                }
            }
            // Detect steep overhang
            // Skip the check if we already found steep overhangs
            bool found_steep_overhang = (pg_extrusion.is_contour && steep_overhang_contour) || (!pg_extrusion.is_contour && steep_overhang_hole);
            if (overhangs_reverse && !found_steep_overhang) {
                std::map<double, ExtrusionPaths> recognization_paths;
                for (const ExtrusionPath &path : paths) {
                    if (recognization_paths.count(path.width))
                        recognization_paths[path.width].emplace_back(std::move(path));
                    else
                        recognization_paths.insert(std::pair<double, ExtrusionPaths>(path.width, {std::move(path)}));
                }
                for (const auto &it : recognization_paths) {
                    Polylines be_clipped;

                    for (const ExtrusionPath &p : it.second) {
                        be_clipped.emplace_back(std::move(p.polyline));
                    }

                    BoundingBox extrusion_bboxs = get_extents(be_clipped);

                    if (detect_steep_overhang(perimeter_generator.config, pg_extrusion.is_contour, extrusion_bboxs, it.first, be_clipped, perimeter_generator.lower_slices,
                        steep_overhang_contour, steep_overhang_hole)) {
                        break;
                    }
                }
            }

            // Edge: Arachne lays the overhang part of a wall at the wall's own width: thick_polyline_to_multi_path keeps the
            // overhang flow as it is only when it is a round, thick bridge. With thick bridges off the overhang flow is a
            // wall's flow with the bridge flow ratio applied (LayerRegion::bridging_flow), and the ratio was lost with the
            // width. Apply it to what Arachne laid, as the classic walls have it.
            auto append_overhang = [&perimeter_generator](ExtrusionPaths &dst, const ClipperZUtils::ZPaths &overhangs) {
                const size_t first = dst.size();
                extrusion_paths_append(dst, overhangs, erOverhangPerimeter, perimeter_generator.overhang_flow);
                const Flow  &overhang_flow = perimeter_generator.overhang_flow;
                const double ratio         = perimeter_generator.config->bridge_flow.value;
                if (overhang_flow.bridge() || ratio <= 0. || ratio == 1.)
                    return;
                for (size_t i = first; i < dst.size(); ++i) {
                    ExtrusionPath &path = dst[i];
                    if (path.width <= path.height)
                        continue; // Flow::with_flow_ratio() takes a flat extrusion
                    const Flow flow = Flow(path.width, path.height, overhang_flow.nozzle_diameter()).with_flow_ratio(ratio);
                    path.mm3_per_mm = flow.mm3_per_mm();
                    path.width      = flow.width();
                    path.height     = flow.height();
                }
            };

            // get overhang paths by checking what parts of this loop fall
            // outside the grown lower slices (thus where the distance between
            // the loop centerline and original lower slices is >= half nozzle diameter
            if (over_support_clip_paths.empty()) {
                append_overhang(paths, clip_extrusion(extrusion_path, lower_slices_paths, ctDifference));
            } else {
                // Ultra (over-support walls): the loop's OWN flow, not the bridging flow.
                extrusion_paths_append(paths, clip_extrusion(extrusion_path, over_support_clip_paths, ctIntersection),
                    erOverSupportPerimeter,
                    is_external ? perimeter_generator.ext_perimeter_flow : perimeter_generator.perimeter_flow);
                append_overhang(paths, clip_extrusion(extrusion_path, non_overhang_clip_paths, ctDifference));
            }

            // Reapply the nearest point search for starting point.
            // We allow polyline reversal because Clipper may have randomly reversed polylines during clipping.
            // Arachne sometimes creates extrusion with zero-length (just two same endpoints);
            if (!paths.empty()) {
                Point start_point = paths.front().first_point();
                if (!extrusion->is_closed) {
                    // Especially for open extrusion, we need to select a starting point that is at the start
                    // or the end of the extrusions to make one continuous line. Also, we prefer a non-overhang
                    // starting point.
                    struct PointInfo
                    {
                        size_t occurrence = 0;
                        bool   is_overhang = false;
                    };
                    std::unordered_map<Point, PointInfo, PointHash> point_occurrence;
                    for (const ExtrusionPath& path : paths) {
                        ++point_occurrence[path.polyline.first_point()].occurrence;
                        ++point_occurrence[path.polyline.last_point()].occurrence;
                        if (path.role() == erOverhangPerimeter) {
                            point_occurrence[path.polyline.first_point()].is_overhang = true;
                            point_occurrence[path.polyline.last_point()].is_overhang = true;
                        }
                    }

                    // Prefer non-overhang point as a starting point.
                    for (const std::pair<Point, PointInfo> pt : point_occurrence)
                        if (pt.second.occurrence == 1) {
                            start_point = pt.first;
                            if (!pt.second.is_overhang) {
                                start_point = pt.first;
                                break;
                            }
                        }
                }

                // Edge: a closed loop that the greedy chain leaves with a gap is put back together (a fuzzy
                // skin start vertex spike crossing the overhang boundary twice at one point split it in two).
                if (extrusion->is_closed)
                    chain_and_reorder_closed_loop_paths(paths, &start_point);
                else
                    chain_and_reorder_extrusion_paths(paths, &start_point);

                if (overhangs_reverse) {
                    for (const ExtrusionPath& path : paths) {
                        if (path.role() == erOverhangPerimeter) {
                            if (pg_extrusion.is_contour)
                                steep_overhang_contour = true;
                            else
                                steep_overhang_hole = true;
                            break;
                        }
                    }
                }
            }
        }
        else {
            if (overhangs_reverse && perimeter_generator.layer_id > perimeter_generator.object_config->raft_layers) {
                // Always reverse if detect overhang wall is not enabled
                steep_overhang_contour = true;
                steep_overhang_hole    = true;
            }

            extrusion_paths_append(paths, *extrusion, role, is_external ? perimeter_generator.ext_perimeter_flow : perimeter_generator.perimeter_flow);
        }

        // Append paths to collection.
        if (!paths.empty()) {
            const int inset_idx = int(extrusion->inset_idx);
            for (ExtrusionPath &path : paths)
                path.inset_idx = inset_idx;

            // Ultra: offset layers - odd walls are raised by half the layer height.
            // Applied to the flat path list so every loop/multipath built from it inherits it.
            if (extrusion->inset_idx % 2 == 1 && perimeter_generator.config->offset_layers)
                for (ExtrusionPath &path : paths)
                    offset_layers_apply(perimeter_generator, path);

            if (extrusion->is_closed) {
                ExtrusionLoop extrusion_loop(std::move(paths), pg_extrusion.is_contour ? elrDefault : elrHole);
                extrusion_loop.make_counter_clockwise();
                // TODO: it seems in practice that ExtrusionLoops occasionally have significantly disconnected paths,
                // triggering the asserts below. Is this a problem?
                for (auto it = std::next(extrusion_loop.paths.begin()); it != extrusion_loop.paths.end(); ++it) {
                    assert(it->polyline.points.size() >= 2);
                    assert(std::prev(it)->polyline.last_point() == it->polyline.first_point());
                }
                assert(extrusion_loop.paths.front().first_point() == extrusion_loop.paths.back().last_point());

                extrusion_loop.inset_idx = inset_idx;
                extrusion_coll.append(std::move(extrusion_loop));
            }
            else {
                // Because we are processing one ExtrusionLine all ExtrusionPaths should form one connected path.
                // But there is possibility that due to numerical issue there is poss
                // TODO: do we need some tolerance for disconnected paths below?
                for (auto it = std::next(paths.begin()); it != paths.end(); ++it) {
                    assert(it->polyline.points.size() >= 2);
                    assert(std::prev(it)->polyline.last_point() == it->polyline.first_point());
                }
                ExtrusionMultiPath multi_path;
                multi_path.paths.emplace_back(std::move(paths.front()));
                multi_path.inset_idx = inset_idx;

                for (auto it_path = std::next(paths.begin()); it_path != paths.end(); ++it_path) {
                    if (multi_path.paths.back().last_point() != it_path->first_point()) {
                        extrusion_coll.append(ExtrusionMultiPath(std::move(multi_path)));
                        multi_path = ExtrusionMultiPath();
                        multi_path.inset_idx = inset_idx;
                    }
                    multi_path.paths.emplace_back(std::move(*it_path));
                }

                extrusion_coll.append(ExtrusionMultiPath(std::move(multi_path)));
            }
        }
    }

    return extrusion_coll;
}

// ORCA: only_one_wall_top acts on top surfaces, so without a top shell there is nothing for it to act on: zero top
// shell layers retype the top surfaces as internal, see LayerRegion::prepare_fill_surfaces(). A 0% top surface
// density does leave a top surface - just an unfilled one - so it does not disable the feature.
// ConfigManipulation::toggle_print_fff_options() hides the option under the same condition, so a profile that left
// it enabled does not act behind a hidden checkbox.
static bool has_top_shell_layers(const PrintRegionConfig &config)
{
    return config.top_shell_layers.value > 0;
}

// ORCA: only_one_wall_first_layer thins the first layer to a single wall, the bottom counterpart of the above and
// gated the same way: zero bottom shell layers retype the bottom surfaces as internal, so that wall would ring
// sparse infill on the bed. The bottom surface density plays no part - an unfilled bottom surface is still a bottom
// surface, exactly as for the top - and it cannot reach zero anyway, being capped at a 10% minimum.
// only_one_wall_bottom is gated the same way.
static bool has_bottom_shell_layers(const PrintRegionConfig &config)
{
    return config.bottom_shell_layers.value > 0;
}

// ORCA: the inner walls are only given up when a top fill takes their space, and it has to actually reach it -
// a 0% top surface density leaves no fill at all, and without top_surface_expansion the fill never grows over
// them. Either way the original generation is kept (re-onion the not-top region), which is what users of
// only_one_wall_top alone have always got.
static bool top_fill_replaces_inner_walls(const PrintRegionConfig &config)
{
    return has_top_shell_layers(config) && config.top_surface_density.value > 0 && config.top_surface_expansion.value > 0;
}

// ORCA: only_one_wall_top - how much of a wall runs over the top surface, measured along its centerline. The
// vertices alone do not tell: a wall can cross the top between two vertices that both sit next to a feature
// that keeps rising, which is what a long straight wall along a wide ledge looks like. (Orca #17597)
static double over_top_length(const Polyline &centerline, const ExPolygons &top_region, const BoundingBox &top_region_bbox)
{
    if (! get_extents(centerline).overlap(top_region_bbox))
        return 0.;
    return total_length(intersection_pl(Polylines{ centerline }, top_region));
}

// ORCA: the area the top fill takes, the top fills grown by half the outer wall spacing to meet the outer wall.
static ExPolygons top_fill_area(const ExPolygons &top_fills, const ExPolygons &fill_clip, coord_t ext_perimeter_spacing)
{
    return intersection_ex(fill_clip, offset_ex(top_fills, double(ext_perimeter_spacing / 2)));
}

// ORCA: only_one_wall_top for Arachne - cut out of the already generated inner walls the parts running over the top
// surface, so geometry that continues upward keeps its walls. A wall too short over the top to be worth slitting open
// is left whole, its footprint reported in kept_over_top for the caller to withhold from the top fill.
static void clip_inner_walls_over_top(std::vector<Arachne::VariableWidthLines> &inner_perimeters, const ExPolygons &top_region, coord_t perimeter_width, Polygons &kept_over_top)
{
    const BoundingBox top_region_bbox = get_extents(top_region).inflated(SCALED_EPSILON);
    auto centerline_of = [](const Arachne::ExtrusionLine &el) {
        Polyline centerline;
        centerline.points.reserve(el.junctions.size());
        for (const Arachne::ExtrusionJunction &j : el.junctions)
            centerline.points.emplace_back(j.p);
        return centerline;
    };
    auto covered_by = [&centerline_of](const Arachne::ExtrusionLine &el) {
        coord_t width = 0;
        for (const Arachne::ExtrusionJunction &j : el.junctions)
            width = std::max(width, j.w);
        return offset(centerline_of(el), float(width) / 2.f);
    };
    // Pull the cut back by half a wall width: the clip severs the centerline, but the bead's rounded end
    // extends half a width past its endpoint and would otherwise overlap the top fill.
    ClipperZUtils::ZPaths top_paths_z;
    for (const Polygon &poly : to_polygons(offset_ex(top_region, float(perimeter_width) / 2.f))) {
        top_paths_z.emplace_back();
        ClipperZUtils::ZPath &out = top_paths_z.back();
        out.reserve(poly.points.size());
        for (const Point &pt : poly.points)
            out.emplace_back(pt.x(), pt.y(), 0);
    }
    for (Arachne::VariableWidthLines &inner_perimeter : inner_perimeters) {
        Arachne::VariableWidthLines kept;
        kept.reserve(inner_perimeter.size());
        for (Arachne::ExtrusionLine &el : inner_perimeter) {
            if (el.empty())
                continue;
            const Polyline centerline = centerline_of(el);
            const double   over       = over_top_length(centerline, top_region, top_region_bbox);
            if (over <= 0.) {
                kept.emplace_back(std::move(el));
                continue;
            }
            ClipperZUtils::ZPath subject;
            subject.reserve(el.size());
            for (const Arachne::ExtrusionJunction &j : el.junctions)
                subject.emplace_back(j.p.x(), j.p.y(), j.w);
            if (over >= clipper_z_path_length(subject) - double(SCALED_EPSILON))
                continue; // the clip below would return nothing anyway
            ClipperZUtils::ZPaths pieces = clip_extrusion(subject, top_paths_z, ctDifference);

            // Clipper treats the subject as an open polyline, so it also cuts a closed loop at its (arbitrary)
            // start vertex and may reverse pieces. Stitch pieces sharing an endpoint back together.
            auto same_pt = [](const ClipperZUtils::ZPoint &p, const ClipperZUtils::ZPoint &q) {
                return std::abs(p.x() - q.x()) <= SCALED_EPSILON && std::abs(p.y() - q.y()) <= SCALED_EPSILON;
            };
            for (size_t i = 0; i < pieces.size(); ++ i) {
                for (size_t j = i + 1; j < pieces.size();) {
                    ClipperZUtils::ZPath &a = pieces[i];
                    ClipperZUtils::ZPath &b = pieces[j];
                    if (same_pt(a.front(), b.front()) || same_pt(a.front(), b.back()))
                        std::reverse(a.begin(), a.end());
                    if (same_pt(a.back(), b.back()))
                        std::reverse(b.begin(), b.end());
                    if (same_pt(a.back(), b.front())) {
                        a.insert(a.end(), b.begin() + 1, b.end());
                        pieces.erase(pieces.begin() + j);
                        j = i + 1; // the merged path has new endpoints, restart the scan
                    } else
                        ++ j;
                }
            }

            // If the clip removed next to nothing, keep the loop untouched instead of slitting it open. The
            // half-width pull-back above already costs about one width per crossing, hence two widths.
            double kept_length = 0.;
            for (const ClipperZUtils::ZPath &path : pieces)
                kept_length += clipper_z_path_length(path);
            if (clipper_z_path_length(subject) - kept_length < 2. * double(perimeter_width)) {
                append(kept_over_top, covered_by(el));
                kept.emplace_back(std::move(el));
                continue;
            }

            for (const ClipperZUtils::ZPath &path : pieces) {
                Arachne::ExtrusionLine clipped(el.inset_idx, el.is_odd);
                clipped.junctions.reserve(path.size());
                for (const ClipperZUtils::ZPoint &pt : path)
                    clipped.junctions.emplace_back(Point(pt.x(), pt.y()), coord_t(pt.z()), el.inset_idx);
                // Discard tiny leftovers that would print as zits.
                if (clipped.size() >= 2 && clipped.getLength() >= perimeter_width)
                    kept.emplace_back(std::move(clipped));
            }
        }
        inner_perimeter = std::move(kept);
    }
}

// ORCA: only_one_wall_top - widest bead of the given walls.
static coord_t widest_bead(const std::vector<Arachne::VariableWidthLines> &walls)
{
    coord_t widest = 0;
    for (const Arachne::VariableWidthLines &group : walls)
        for (const Arachne::ExtrusionLine &el : group)
            for (const Arachne::ExtrusionJunction &j : el.junctions)
                widest = std::max(widest, j.w);
    return widest;
}

// ORCA: only_one_wall_top - length of the walls running further than tolerance from the reference walls, outside the
// excluded area.
static double length_off_reference(const std::vector<Arachne::VariableWidthLines> &walls, const Arachne::VariableWidthLines &reference,
                                   const ExPolygons &excluded, coord_t tolerance)
{
    auto append_centerlines = [](const Arachne::VariableWidthLines &lines, Polylines &out) {
        for (const Arachne::ExtrusionLine &el : lines) {
            if (el.junctions.size() < 2)
                continue;
            Polyline &centerline = out.emplace_back();
            centerline.points.reserve(el.junctions.size());
            for (const Arachne::ExtrusionJunction &j : el.junctions)
                centerline.points.emplace_back(j.p);
        }
    };
    Polylines wall_centerlines;
    Polylines reference_centerlines;
    for (const Arachne::VariableWidthLines &group : walls)
        append_centerlines(group, wall_centerlines);
    append_centerlines(reference, reference_centerlines);

    Polylines off_reference = diff_pl(wall_centerlines, offset(reference_centerlines, float(tolerance)));
    if (! excluded.empty())
        off_reference = diff_pl(off_reference, excluded);
    return total_length(off_reference);
}

// ORCA: only_one_wall_top - area covered by the given walls at their local widths.
static Polygons walls_footprint(const Arachne::VariableWidthLines &walls)
{
    Polygons footprint;
    for (const Arachne::ExtrusionLine &el : walls)
        for (size_t i = 1; i < el.junctions.size(); ++ i) {
            const Arachne::ExtrusionJunction &a     = el.junctions[i - 1];
            const Arachne::ExtrusionJunction &b     = el.junctions[i];
            const coord_t                     width = std::max(a.w, b.w);
            if (width > 0)
                append(footprint, offset(Polyline(a.p, b.p), float(width) / 2.f));
        }
    return union_(footprint);
}

// ORCA: the classic generator's one wall threshold.
double PerimeterGenerator::one_wall_min_width() const
{
    return std::max(double(this->ext_perimeter_flow.scaled_spacing() / 2. + 10),
                    scale_(config->min_width_top_surface.get_abs_value(unscale_(this->perimeter_flow.scaled_width()))));
}

bool PerimeterGenerator::has_open_top(const ExPolygon &slice) const
{
    return this->open_tops != nullptr &&
           ! intersection_ex(ExPolygons{ slice }, ClipperUtils::clip_clipper_polygons_with_subject_bbox(*this->open_tops, get_extents(slice).inflated(SCALED_EPSILON))).empty();
}

void PerimeterGenerator::split_top_surfaces(const ExPolygons &orig_polygons, ExPolygons &top_fills,
                                            ExPolygons &non_top_polygons, ExPolygons &fill_clip) const {
    // other perimeters
    coord_t perimeter_width = this->perimeter_flow.scaled_width();
    coord_t perimeter_spacing = this->perimeter_flow.scaled_spacing();

    // external perimeters
    coord_t ext_perimeter_spacing = this->ext_perimeter_flow.scaled_spacing();

    // don't takes into account too thin areas
    // get boungding box of last
    BoundingBox last_box = get_extents(orig_polygons);
    last_box.offset(SCALED_EPSILON);

    // skip if the exposed area is smaller than "min_width_top_surface"
    const double min_width_top_surface = this->one_wall_min_width();

    // get the Polygons upper the polygon this layer
    // Edge: keep the paint-depth same-region path next to interface_shells.
    const bool        use_same_region = object_config->interface_shells || (has_bounded_paint_depth && object_config->paint_depth_solid_interfaces);
    // Without a layer above (an open top on the last layer) nothing covers this one.
    const ExPolygons  upper_same_region = use_same_region && this->upper_slices_same_region != nullptr ? to_expolygons(this->upper_slices_same_region->surfaces) : ExPolygons();
    const ExPolygons &upper             = use_same_region || this->upper_slices == nullptr ? upper_same_region : *this->upper_slices;

    // get the real top surface
    ExPolygons bridge_checker;
    auto nozzle_diameter = nozzle_diameter_for_filament(*this->print_config, unsigned(this->config->wall_filament.value));
    // Check whether surface be bridge or not
    if (this->lower_slices != NULL) {
        // BBS: get the Polygons below the polygon this layer
        Polygons lower_polygons_series_clipped =
            ClipperUtils::clip_clipper_polygons_with_subject_bbox(*this->lower_slices, last_box);
        double bridge_offset = std::max(double(ext_perimeter_spacing), (double(perimeter_width)));
        // SoftFever: improve bridging
        const float bridge_margin =
            std::min(float(scale_(BRIDGE_INFILL_MARGIN)), float(scale_(nozzle_diameter * BRIDGE_INFILL_MARGIN / 0.4)));
        bridge_checker = offset_ex(diff_ex(orig_polygons, lower_polygons_series_clipped, ApplySafetyOffset::Yes),
                                   1.5 * bridge_offset + bridge_margin + perimeter_spacing / 2.);
    }
    ExPolygons delete_bridge = diff_ex(orig_polygons, bridge_checker, ApplySafetyOffset::Yes);

    auto uncovered_by = [&](const ExPolygons &covering) {
        return diff_ex(delete_bridge, offset(ClipperUtils::clip_clipper_polygons_with_subject_bbox(covering, last_box), float(min_width_top_surface)),
                       ApplySafetyOffset::Yes);
    };
    ExPolygons top_polygons = uncovered_by(upper);
    // ORCA: no walls are rerouted round features too narrow for two walls a side, such as lettering.
    // (#1471 / Orca #18307) Keep this filter in split_top_surfaces only — bottoms do not use upper-layer islands.
    if (! top_polygons.empty() && ! top_fill_replaces_inner_walls(*this->config)) {
        ExPolygons wide_upper;
        bool       has_narrow = false;
        for (const ExPolygon &ex : upper)
            if (const BoundingBox bbox = get_extents(ex); last_box.overlap(bbox)) {
                if (last_box.contains(bbox) && offset_ex(ex, -float(ext_perimeter_spacing + perimeter_spacing)).empty())
                    has_narrow = true;
                else
                    wide_upper.emplace_back(ex);
            }
        if (has_narrow)
            top_polygons = uncovered_by(wide_upper);
    }
    if (this->open_tops != nullptr && ! top_polygons.empty())
        top_polygons = diff_ex(top_polygons, offset(ClipperUtils::clip_clipper_polygons_with_subject_bbox(*this->open_tops, last_box), float(min_width_top_surface)),
                               ApplySafetyOffset::Yes);

    this->split_exposed_surfaces(orig_polygons, top_polygons, top_fills, &non_top_polygons, fill_clip);
}

// ORCA: bridges count as bottom surfaces, unlike top ones.
void PerimeterGenerator::split_bottom_surfaces(const ExPolygons &orig_polygons, ExPolygons &bottom_fills, ExPolygons &fill_clip) const
{
    const BoundingBox orig_box = get_extents(orig_polygons).inflated(SCALED_EPSILON);
    const Polygons    lower    = offset(ClipperUtils::clip_clipper_polygons_with_subject_bbox(*this->lower_slices, orig_box),
                                        float(this->one_wall_min_width()));
    this->split_exposed_surfaces(orig_polygons, diff_ex(orig_polygons, lower, ApplySafetyOffset::Yes), bottom_fills, nullptr, fill_clip);
}

// ORCA: grows the thresholded top or bottom surface into the area its fill takes.
void PerimeterGenerator::split_exposed_surfaces(const ExPolygons &orig_polygons, const ExPolygons &exposed, ExPolygons &fills,
                                                ExPolygons *non_exposed_polygons, ExPolygons &fill_clip) const
{
    // other perimeters
    coord_t perimeter_spacing = this->perimeter_flow.scaled_spacing();

    // external perimeters
    coord_t ext_perimeter_width = this->ext_perimeter_flow.scaled_width();
    coord_t ext_perimeter_spacing = this->ext_perimeter_flow.scaled_spacing();

    bool has_gap_fill = this->config->gap_infill_speed.values.front() > 0;

    // split the polygons with top/not_top
    // get the offset from solid surface anchor
    coord_t offset_top_surface =
        scale_(0.9 * (config->wall_loops.value == 0
                          ? 0.
                          : unscaled(double(ext_perimeter_width +
                                            perimeter_spacing * int(int(config->wall_loops.value) - int(1))))));
    // if possible, try to not push the extra perimeters inside the sparse infill
    if (offset_top_surface >
        0.9 * (config->wall_loops.value <= 1 ? 0. : (perimeter_spacing * (config->wall_loops.value - 1))))
        offset_top_surface -=
            coord_t(0.9 * (config->wall_loops.value <= 1 ? 0. : (perimeter_spacing * (config->wall_loops.value - 1))));
    else
        offset_top_surface = 0;

    // set the clip to a virtual "second perimeter"
    fill_clip = offset_ex(orig_polygons, -double(ext_perimeter_spacing));

    // get the not-top surface, from the "real top" but enlarged by external_infill_margin (and the
    // min_width_top_surface we removed a bit before)
    ExPolygons temp_gap;
    if (non_exposed_polygons != nullptr && has_gap_fill)
        temp_gap = diff_ex(exposed, fill_clip);
    ExPolygons inner_polygons =
        diff_ex(orig_polygons,
                offset_ex(exposed, offset_top_surface + this->one_wall_min_width() - double(ext_perimeter_spacing / 2.)),
                ApplySafetyOffset::Yes);
    // get the enlarged top surface, by using inner_polygons instead of upper_slices, and clip it for it to be exactly
    // the polygons to fill.
    // increase by half peri the inner space to fill the frontier between last and stored.
    fills = union_ex(fills, diff_ex(fill_clip, inner_polygons, ApplySafetyOffset::Yes));
    //set the clip to the external wall but go back inside by infill_extrusion_width/2 to be sure the extrusion won't go outside even with a 100% overlap.
    auto nozzle_diameter = nozzle_diameter_for_filament(*this->print_config, unsigned(this->config->wall_filament.value));
    double infill_spacing_unscaled = this->config->sparse_infill_line_width.get_abs_value(nozzle_diameter);
    if (infill_spacing_unscaled == 0) infill_spacing_unscaled = Flow::auto_extrusion_width(frInfill, nozzle_diameter);
    fill_clip = offset_ex(orig_polygons, double(ext_perimeter_spacing / 2.) - scale_(infill_spacing_unscaled / 2.));

    if (non_exposed_polygons != nullptr) {
        // Assigned last, as it may alias orig_polygons.
        ExPolygons non_exposed = intersection_ex(inner_polygons, orig_polygons);
        if (has_gap_fill)
            non_exposed = union_ex(non_exposed, temp_gap);
        *non_exposed_polygons = std::move(non_exposed);
    }
}

// Port "extra perimeters on overhangs" from PrusaSlicer. Original author: PavelMikus pavel.mikus.mail@seznam.cz
// Based on: https://github.com/prusa3d/PrusaSlicer/blob/c05542590d7c2d73eb69bbf7a82a482a075815c1/src/libslic3r/PerimeterGenerator.cpp#L667-L1071
// find out if paths touch - at least one point of one path is within limit distance of second path
bool paths_touch(const ExtrusionPath &path_one, const ExtrusionPath &path_two, double limit_distance)
{
    AABBTreeLines::LinesDistancer<Line> lines_two{path_two.as_polyline().lines()};
    for (size_t pt_idx = 0; pt_idx < path_one.polyline.size(); pt_idx++) {
        if (lines_two.distance_from_lines<false>(path_one.polyline.points[pt_idx]) < limit_distance) { return true; }
    }
    AABBTreeLines::LinesDistancer<Line> lines_one{path_one.as_polyline().lines()};
    for (size_t pt_idx = 0; pt_idx < path_two.polyline.size(); pt_idx++) {
        if (lines_one.distance_from_lines<false>(path_two.polyline.points[pt_idx]) < limit_distance) { return true; }
    }
    return false;
}

Polylines reconnect_polylines(const Polylines &polylines, double limit_distance)
{
    if (polylines.empty())
        return polylines;

    // An ordered map: the result is read out of it below, and has to come in the order of the input (ascending index)
    // with every standard library. Out of an unordered_map it came last to first with libc++ and libstdc++ and first to
    // last with the MSVC library, and that order decides the order the extra perimeters are printed in.
    std::map<size_t, Polyline> connected;
    for (size_t i = 0; i < polylines.size(); i++) {
        if (!polylines[i].empty()) {
            connected.emplace(i, polylines[i]);
        }
    }

    for (size_t a = 0; a < polylines.size(); a++) {
        if (connected.find(a) == connected.end()) {
            continue;
        }
        Polyline &base = connected.at(a);
        for (size_t b = a + 1; b < polylines.size(); b++) {
            if (connected.find(b) == connected.end()) {
                continue;
            }
            Polyline &next = connected.at(b);
            if ((base.last_point() - next.first_point()).cast<double>().squaredNorm() < limit_distance * limit_distance) {
                base.append(std::move(next));
                connected.erase(b);
            } else if ((base.last_point() - next.last_point()).cast<double>().squaredNorm() < limit_distance * limit_distance) {
                base.points.insert(base.points.end(), next.points.rbegin(), next.points.rend());
                connected.erase(b);
            } else if ((base.first_point() - next.last_point()).cast<double>().squaredNorm() < limit_distance * limit_distance) {
                next.append(std::move(base));
                base = std::move(next);
                base.reverse();
                connected.erase(b);
            } else if ((base.first_point() - next.first_point()).cast<double>().squaredNorm() < limit_distance * limit_distance) {
                base.reverse();
                base.append(std::move(next));
                base.reverse();
                connected.erase(b);
            }
        }
    }

    Polylines result;
    for (auto &ext : connected) {
        result.push_back(std::move(ext.second));
    }

    return result;
}

ExtrusionPaths sort_extra_perimeters(const ExtrusionPaths& extra_perims, int index_of_first_unanchored, double extrusion_spacing)
{
    if (extra_perims.empty()) return {};

    std::vector<std::unordered_set<size_t>> dependencies(extra_perims.size());
    for (size_t path_idx = 0; path_idx < extra_perims.size(); path_idx++) {
        for (size_t prev_path_idx = 0; prev_path_idx < path_idx; prev_path_idx++) {
            if (paths_touch(extra_perims[path_idx], extra_perims[prev_path_idx], extrusion_spacing * 1.5f)) {
                       dependencies[path_idx].insert(prev_path_idx);        
            }
        }
    }

    std::vector<bool> processed(extra_perims.size(), false);
    for (int path_idx = 0; path_idx < index_of_first_unanchored; path_idx++) {
        processed[path_idx] = true;
    }

    for (size_t i = index_of_first_unanchored; i < extra_perims.size(); i++) {
        bool change = false;
        for (size_t path_idx = index_of_first_unanchored; path_idx < extra_perims.size(); path_idx++) {
            if (processed[path_idx])
                       continue;
            auto processed_dep = std::find_if(dependencies[path_idx].begin(), dependencies[path_idx].end(),
                                              [&](size_t dep) { return processed[dep]; });
            if (processed_dep != dependencies[path_idx].end()) {
                for (auto it = dependencies[path_idx].begin(); it != dependencies[path_idx].end();) {
                    if (!processed[*it]) {
                        dependencies[*it].insert(path_idx);
                        dependencies[path_idx].erase(it++);
                    } else {
                        ++it;
                    }
                }
                processed[path_idx] = true;
                change              = true;
            }
        }
        if (!change) {
            break;
        }
    }

    Point current_point = extra_perims.begin()->first_point();

    ExtrusionPaths sorted_paths{};
    size_t         null_idx = size_t(-1);
    size_t         next_idx = null_idx;
    bool           reverse  = false;
    while (true) {
        if (next_idx == null_idx) { // find next pidx to print
            double dist = std::numeric_limits<double>::max();
            for (size_t path_idx = 0; path_idx < extra_perims.size(); path_idx++) {
                if (!dependencies[path_idx].empty())
                    continue;
                const auto &path   = extra_perims[path_idx];
                double      dist_a = (path.first_point() - current_point).cast<double>().squaredNorm();
                if (dist_a < dist) {
                    dist     = dist_a;
                    next_idx = path_idx;
                    reverse  = false;
                }
                double dist_b = (path.last_point() - current_point).cast<double>().squaredNorm();
                if (dist_b < dist) {
                    dist     = dist_b;
                    next_idx = path_idx;
                    reverse  = true;
                }
            }
            if (next_idx == null_idx) {
                       break;
            }
        } else {
            // we have valid next_idx, add it to the sorted paths, update dependencies, update current point and potentialy set new next_idx
            ExtrusionPath path = extra_perims[next_idx];
            if (reverse) {
                path.reverse();
            }
            sorted_paths.push_back(path);
            assert(dependencies[next_idx].empty());
            dependencies[next_idx].insert(null_idx);
            current_point = sorted_paths.back().last_point();
            for (size_t path_idx = 0; path_idx < extra_perims.size(); path_idx++) {
                dependencies[path_idx].erase(next_idx);
            }
            double dist = std::numeric_limits<double>::max();
            next_idx    = null_idx;

            for (size_t path_idx = next_idx + 1; path_idx < extra_perims.size(); path_idx++) {
                if (!dependencies[path_idx].empty()) {
                    continue;
                }
                const ExtrusionPath &next_path = extra_perims[path_idx];
                double               dist_a    = (next_path.first_point() - current_point).cast<double>().squaredNorm();
                if (dist_a < dist) {
                    dist     = dist_a;
                    next_idx = path_idx;
                    reverse  = false;
                }
                double dist_b = (next_path.last_point() - current_point).cast<double>().squaredNorm();
                if (dist_b < dist) {
                    dist     = dist_b;
                    next_idx = path_idx;
                    reverse  = true;
                }
            }
            // This compares a squared distance with a length, but nothing depends on its outcome: next_idx was reset to
            // null_idx before the search above, so that search started at path 0 (null_idx + 1 wraps around) and is the
            // same search, from the same point, as the one at the top of the loop that runs when next_idx is cleared
            // here. Both pick the same path and direction. Left as it is in PrusaSlicer and OrcaSlicer.
            if (dist > scaled(5.0)) {
                next_idx = null_idx;
            }
        }
    }

    ExtrusionPaths reconnected;
    reconnected.reserve(sorted_paths.size());
    for (const ExtrusionPath &path : sorted_paths) {
        if (!reconnected.empty() && (reconnected.back().last_point() - path.first_point()).cast<double>().squaredNorm() <
                                        extrusion_spacing * extrusion_spacing * 4.0) {
            reconnected.back().polyline.points.insert(reconnected.back().polyline.points.end(), path.polyline.points.begin(),
                                                      path.polyline.points.end());
        } else {
            reconnected.push_back(path);
        }
    }

    ExtrusionPaths filtered;
    filtered.reserve(reconnected.size());
    for (ExtrusionPath &p : reconnected) {
        if (p.length() > 3 * extrusion_spacing) {
            filtered.push_back(p);
        }
    }

    return filtered;
}

#define EXTRA_PERIMETER_OFFSET_PARAMETERS jtSquare, 0.
// #define EXTRA_PERIM_DEBUG_FILES
// Function will generate extra perimeters clipped over nonbridgeable areas of the provided surface and returns both the new perimeters and
// Polygons filled by those clipped perimeters
// Orca: walls_width is the width of the walls between the edge of the island and infill_area.
std::tuple<std::vector<ExtrusionPaths>, Polygons> generate_extra_perimeters_over_overhangs(ExPolygons               infill_area,
                                                                                           const ExPolygon         &island,
                                                                                           const Polygons          &lower_slices_polygons,
                                                                                           int                      perimeter_count,
                                                                                           float                    walls_width,
                                                                                           const Flow              &overhang_flow,
                                                                                           double                   scaled_resolution,
                                                                                           const PrintObjectConfig &object_config,
                                                                                           const PrintConfig       &print_config)
{
    coord_t anchors_size = std::min(coord_t(scale_(EXTERNAL_INFILL_MARGIN)), overhang_flow.scaled_spacing() * (perimeter_count + 1));

    BoundingBox infill_area_bb = get_extents(infill_area).inflated(SCALED_EPSILON);
    Polygons optimized_lower_slices = ClipperUtils::clip_clipper_polygons_with_subject_bbox(lower_slices_polygons, infill_area_bb);
    Polygons overhangs  = diff(infill_area, optimized_lower_slices);

    if (overhangs.empty()) { return {}; }

    AABBTreeLines::LinesDistancer<Line> lower_layer_aabb_tree{to_lines(optimized_lower_slices)};
    Polygons                            anchors             = intersection(infill_area, optimized_lower_slices);
    Polygons                            inset_anchors       = diff(anchors,
                                                                   expand(overhangs, anchors_size + 0.1 * overhang_flow.scaled_width(), EXTRA_PERIMETER_OFFSET_PARAMETERS));
    Polygons                            inset_overhang_area = diff(infill_area, inset_anchors);

#ifdef EXTRA_PERIM_DEBUG_FILES
    {
        BoundingBox bbox = get_extents(inset_overhang_area);
        bbox.offset(scale_(1.));
        ::Slic3r::SVG svg(debug_out_path("inset_overhang_area").c_str(), bbox);
        for (const Line &line : to_lines(inset_anchors)) svg.draw(line, "purple", scale_(0.25));
        for (const Line &line : to_lines(inset_overhang_area)) svg.draw(line, "red", scale_(0.15));
        svg.Close();
    }
#endif

    const Polygons lower_slices_below_walls = ClipperUtils::clip_clipper_polygons_with_subject_bbox(lower_slices_polygons,
                                                                                                    infill_area_bb.inflated(2. * walls_width));

    Polygons inset_overhang_area_left_unfilled;

    std::vector<ExtrusionPaths> extra_perims; // overhang region -> extrusion paths
    for (const ExPolygon &overhang : union_ex(to_expolygons(inset_overhang_area))) {
        Polygons overhang_to_cover = to_polygons(overhang);
        Polygons expanded_overhang_to_cover = expand(overhang_to_cover, 1.1 * overhang_flow.scaled_spacing());
        Polygons shrinked_overhang_to_cover = shrink(overhang_to_cover, 0.1 * overhang_flow.scaled_spacing());

        Polygons real_overhang = intersection(overhang_to_cover, overhangs);
        if (real_overhang.empty()) {
            inset_overhang_area_left_unfilled.insert(inset_overhang_area_left_unfilled.end(), overhang_to_cover.begin(),
                                                     overhang_to_cover.end());
            continue;
        }
        ExtrusionPaths &overhang_region = extra_perims.emplace_back();

        Polygons anchoring         = intersection(expanded_overhang_to_cover, inset_anchors);
        Polygons perimeter_polygon = offset(union_(expand(overhang_to_cover, 0.1 * overhang_flow.scaled_spacing()), anchoring),
                                            -overhang_flow.scaled_spacing() * 0.6);

        // Orca: Measure what holds the overhang from below its walls too. Over a thin support the infill area has little or no
        // anchor of its own, and a bridge between two of them would look like an overhang that nothing holds.
        // Grow the overhang in small steps inside the island, so that a support across a slot or a gap does not count.
        const ExPolygons real_overhang_ex   = union_ex(real_overhang);
        Polygons         overhang_and_walls = real_overhang;
        for (Polygons &walls : Algorithm::expand_expolygons(real_overhang_ex, diff_ex(ExPolygons{island}, real_overhang_ex), walls_width,
                                                            scaled<float>(0.2), std::numeric_limits<size_t>::max()))
            append(overhang_and_walls, std::move(walls));
        overhang_and_walls = union_(overhang_and_walls);

        Polygons hanging               = diff(overhang_and_walls, lower_slices_below_walls);
        Polygon  anchoring_convex_hull = Geometry::convex_hull(intersection(overhang_and_walls, lower_slices_below_walls));
        double   unbridgeable_area     = area(diff(hanging, {anchoring_convex_hull}));

        auto [dir, unsupp_dist] = detect_bridging_direction(hanging, lower_slices_below_walls);

#ifdef EXTRA_PERIM_DEBUG_FILES
        {
            BoundingBox bbox = get_extents(anchoring_convex_hull);
            bbox.offset(scale_(1.));
            ::Slic3r::SVG svg(debug_out_path("bridge_check").c_str(), bbox);
            for (const Line &line : to_lines(perimeter_polygon)) svg.draw(line, "purple", scale_(0.25));
            for (const Line &line : to_lines(real_overhang)) svg.draw(line, "red", scale_(0.20));
            for (const Line &line : to_lines(anchoring_convex_hull)) svg.draw(line, "green", scale_(0.15));
            for (const Line &line : to_lines(anchoring)) svg.draw(line, "yellow", scale_(0.10));
            for (const Line &line : to_lines(diff_ex(perimeter_polygon, {anchoring_convex_hull}))) svg.draw(line, "black", scale_(0.10));
            for (const Line &line : to_lines(diff_pl(to_polylines(diff(real_overhang, anchors)), expand(anchors, float(SCALED_EPSILON)))))
                svg.draw(line, "blue", scale_(0.30));
            svg.Close();
        }
#endif

        if (unbridgeable_area < 0.2 * area(hanging) && unsupp_dist < total_length(hanging) * 0.2) {
            inset_overhang_area_left_unfilled.insert(inset_overhang_area_left_unfilled.end(),overhang_to_cover.begin(),overhang_to_cover.end());
            perimeter_polygon.clear();
        } else {
            //  fill the overhang with perimeters
            int continuation_loops = 2;
            while (continuation_loops >= 0) {
                auto prev = perimeter_polygon;
                // prepare next perimeter lines
                Polylines perimeter = intersection_pl(to_polylines(perimeter_polygon), shrinked_overhang_to_cover);

                // do not add the perimeter to result yet, first check if perimeter_polygon is not empty after shrinking - this would mean
                //  that the polygon was possibly too small for full perimeter loop and in that case try gap fill first
                perimeter_polygon = union_(perimeter_polygon, anchoring);
                perimeter_polygon = intersection(offset(perimeter_polygon, -overhang_flow.scaled_spacing()), expanded_overhang_to_cover);

                if (perimeter_polygon.empty()) { // fill possible gaps of single extrusion width
                    Polygons shrinked = intersection(offset(prev, -0.3 * overhang_flow.scaled_spacing()), expanded_overhang_to_cover);
                    if (!shrinked.empty()) {
                        extrusion_paths_append(overhang_region, reconnect_polylines(perimeter, overhang_flow.scaled_spacing()),
                                               ExtrusionRole::erOverhangPerimeter, overhang_flow.mm3_per_mm(), overhang_flow.width(),
                                               overhang_flow.height());
                    }

                    Polylines  fills;
                    ExPolygons gap = shrinked.empty() ? offset_ex(prev, overhang_flow.scaled_spacing() * 0.5) : to_expolygons(shrinked);

                    for (const ExPolygon &ep : gap) {
                        ep.medial_axis(0.75 * overhang_flow.scaled_width(), 3.0 * overhang_flow.scaled_spacing(), &fills);
                    }
                    if (!fills.empty()) {
                        fills = intersection_pl(fills, shrinked_overhang_to_cover);
                        extrusion_paths_append(overhang_region, reconnect_polylines(fills, overhang_flow.scaled_spacing()),
                                               ExtrusionRole::erOverhangPerimeter, overhang_flow.mm3_per_mm(), overhang_flow.width(),
                                               overhang_flow.height());
                    }
                    break;
                } else {
                    extrusion_paths_append(overhang_region, reconnect_polylines(perimeter, overhang_flow.scaled_spacing()),
                                           ExtrusionRole::erOverhangPerimeter, overhang_flow.mm3_per_mm(), overhang_flow.width(),
                                           overhang_flow.height());
                }

                if (intersection(perimeter_polygon, real_overhang).empty()) { continuation_loops--; }

                if (prev == perimeter_polygon) {
#ifdef EXTRA_PERIM_DEBUG_FILES
                    BoundingBox bbox = get_extents(perimeter_polygon);
                    bbox.offset(scale_(5.));
                    ::Slic3r::SVG svg(debug_out_path("perimeter_polygon").c_str(), bbox);
                    for (const Line &line : to_lines(perimeter_polygon)) svg.draw(line, "blue", scale_(0.25));
                    for (const Line &line : to_lines(overhang_to_cover)) svg.draw(line, "red", scale_(0.20));
                    for (const Line &line : to_lines(real_overhang)) svg.draw(line, "green", scale_(0.15));
                    for (const Line &line : to_lines(anchoring)) svg.draw(line, "yellow", scale_(0.10));
                    svg.Close();
#endif
                    break;
                }
            }

            perimeter_polygon = expand(perimeter_polygon, 0.5 * overhang_flow.scaled_spacing());
            perimeter_polygon = union_(perimeter_polygon, anchoring);
            inset_overhang_area_left_unfilled.insert(inset_overhang_area_left_unfilled.end(), perimeter_polygon.begin(),perimeter_polygon.end());

#ifdef EXTRA_PERIM_DEBUG_FILES
            BoundingBox bbox = get_extents(inset_overhang_area);
            bbox.offset(scale_(2.));
            ::Slic3r::SVG svg(debug_out_path("pre_final").c_str(), bbox);
            for (const Line &line : to_lines(perimeter_polygon)) svg.draw(line, "blue", scale_(0.05));
            for (const Line &line : to_lines(anchoring)) svg.draw(line, "green", scale_(0.05));
            for (const Line &line : to_lines(overhang_to_cover)) svg.draw(line, "yellow", scale_(0.05));
            for (const Line &line : to_lines(inset_overhang_area_left_unfilled)) svg.draw(line, "red", scale_(0.05));
            svg.Close();
#endif
            overhang_region.erase(std::remove_if(overhang_region.begin(), overhang_region.end(),
                                                 [](const ExtrusionPath &p) { return p.empty(); }),
                                  overhang_region.end());

            if (!overhang_region.empty()) {
                // there is a special case, where the first (or last) generated overhang perimeter eats all anchor space.
                // When this happens, the first overhang perimeter is also a closed loop, and needs special check
                // instead of the following simple is_anchored lambda, which checks only the first and last point (not very useful on closed
                // polyline)
                bool first_overhang_is_closed_and_anchored =
                    (overhang_region.front().first_point() == overhang_region.front().last_point() &&
                     !intersection_pl(overhang_region.front().polyline, optimized_lower_slices).empty());
                     
                auto is_anchored = [&lower_layer_aabb_tree](const ExtrusionPath &path) {
                    return lower_layer_aabb_tree.distance_from_lines<true>(path.first_point()) <= 0 ||
                           lower_layer_aabb_tree.distance_from_lines<true>(path.last_point()) <= 0;
                };
                if (!first_overhang_is_closed_and_anchored) {
                    std::reverse(overhang_region.begin(), overhang_region.end());
                } else {
                    // Start the loop at its point furthest onto the lower layer (the signed distance is negative inside).
                    // The loop is a closed polyline, its last point repeats the first: drop that point before turning the
                    // loop and close it again afterwards, or the old start stays in the path twice and the loop is left
                    // open at its new start.
                    Points &loop = overhang_region.front().polyline.points;
                    loop.pop_back();
                    size_t min_dist_idx = 0;
                    double min_dist = std::numeric_limits<double>::max();
                    for (size_t i = 0; i < loop.size(); i++) {
                        // The comparison must not be part of the initializer: "double d = distance < min_dist" made d 0 or 1.
                        if (double d = lower_layer_aabb_tree.distance_from_lines<true>(loop[i]); d < min_dist) {
                            min_dist = d;
                            min_dist_idx = i;
                        }
                    }
                    std::rotate(loop.begin(), loop.begin() + min_dist_idx, loop.end());
                    loop.push_back(loop.front());
                }
                auto first_unanchored          = std::stable_partition(overhang_region.begin(), overhang_region.end(), is_anchored);
                int  index_of_first_unanchored = first_unanchored - overhang_region.begin();
                overhang_region = sort_extra_perimeters(overhang_region, index_of_first_unanchored, overhang_flow.scaled_spacing());
            }
        }
    }

#ifdef EXTRA_PERIM_DEBUG_FILES
    BoundingBox bbox = get_extents(inset_overhang_area);
    bbox.offset(scale_(2.));
    ::Slic3r::SVG svg(debug_out_path(("final" + std::to_string(rand())).c_str()).c_str(), bbox);
    for (const Line &line : to_lines(inset_overhang_area_left_unfilled)) svg.draw(line, "blue", scale_(0.05));
    for (const Line &line : to_lines(inset_overhang_area)) svg.draw(line, "green", scale_(0.05));
    for (const Line &line : to_lines(diff(inset_overhang_area, inset_overhang_area_left_unfilled))) svg.draw(line, "yellow", scale_(0.05));
    svg.Close();
#endif

    inset_overhang_area_left_unfilled = union_(inset_overhang_area_left_unfilled);

    return {extra_perims, diff(inset_overhang_area, inset_overhang_area_left_unfilled)};
}

void PerimeterGenerator::apply_extra_perimeters(ExPolygons &infill_area, const ExPolygon &island)
{
    if (!m_spiral_vase && this->lower_slices != nullptr && this->config->detect_overhang_wall && this->config->extra_perimeters_on_overhangs &&
        this->config->wall_loops > 0 && this->layer_id > this->object_config->raft_layers) {
        // Generate extra perimeters on overhang areas, and cut them to these parts only, to save print time and material
        const float walls_width = float(this->ext_perimeter_flow.scaled_width() + (this->config->wall_loops - 1) * this->perimeter_flow.scaled_width());
        auto [extra_perimeters, filled_area] = generate_extra_perimeters_over_overhangs(infill_area, island, this->lower_slices_polygons(),
                                                                                        this->config->wall_loops, walls_width, this->overhang_flow,
                                                                                        this->m_scaled_resolution, *this->object_config,
                                                                                        *this->print_config);
        if (!extra_perimeters.empty()) {
            ExtrusionEntityCollection *this_islands_perimeters = static_cast<ExtrusionEntityCollection *>(this->loops->entities.back());
            ExtrusionEntityCollection  new_perimeters{};
            new_perimeters.no_sort = this_islands_perimeters->no_sort;
            for (const ExtrusionPaths &paths : extra_perimeters) {
                new_perimeters.append(paths);
            }
            new_perimeters.append(this_islands_perimeters->entities);
            this_islands_perimeters->swap(new_perimeters);

            SurfaceCollection orig_surfaces = *this->fill_surfaces;
            this->fill_surfaces->clear();
            for (const auto &surface : orig_surfaces.surfaces) {
                auto new_surfaces = diff_ex({surface.expolygon}, filled_area);
                this->fill_surfaces->append(new_surfaces, surface);
            }
        }
    }
}

// Reorient loop direction
static void reorient_perimeters(ExtrusionEntityCollection &entities, bool steep_overhang_contour, bool steep_overhang_hole, bool reverse_internal_only)
{
    if (steep_overhang_hole || steep_overhang_contour) {
        for (auto entity : entities) {
            if (entity->is_loop()) {
                ExtrusionLoop *eloop = static_cast<ExtrusionLoop *>(entity);
                // Only reverse when needed
                bool need_reverse = ((eloop->loop_role() & elrHole) == elrHole) ? steep_overhang_hole : steep_overhang_contour;
                
                bool isExternal = false;
                if(reverse_internal_only){
                    for(auto path : eloop->paths){
                        if(path.role() == erExternalPerimeter){
                            isExternal = true;
                            break;
                        }
                    }
                }
                
                if (need_reverse && !isExternal) {
                    eloop->make_clockwise();
                }
            }
        }
    }
}

// A loop made of nothing but overhang paths lies entirely off the lower layer. (port of OrcaSlicer#15411)
static bool is_unsupported_loop(const ExtrusionEntity *entity)
{
    if (!entity->is_loop())
        return false;
    const ExtrusionPaths &paths = static_cast<const ExtrusionLoop *>(entity)->paths;
    return !paths.empty() && std::all_of(paths.begin(), paths.end(),
                                         [](const ExtrusionPath &path) { return path.role() == erOverhangPerimeter; });
}

// ORCA: A wall loop with nothing under it has nothing to lean on, so whatever the configured wall
// sequence it is extruded after the loops that anchor it, innermost first. A loop that runs alongside
// an anchored one belongs to the same wall stack and keeps its place ahead of the infill, which needs
// it as an anchor; one that touches nothing has only that infill to rest on, so it is flagged for the
// G-code writer to hold it back until the infill is down.
static void defer_unsupported_loops(const PerimeterGenerator &perimeter_generator, ExtrusionEntityCollection &entities)
{
    if (!perimeter_generator.config->unsupported_wall_last)
        return;

    ExtrusionEntitiesPtr &src = entities.entities;
    auto first_deferred = std::stable_partition(src.begin(), src.end(),
                                                [](const ExtrusionEntity *entity) { return !is_unsupported_loop(entity); });
    if (first_deferred == src.end())
        return;

    std::stable_sort(first_deferred, src.end(),
                     [](const ExtrusionEntity *lhs, const ExtrusionEntity *rhs) { return lhs->inset_idx > rhs->inset_idx; });

    auto collect_lines = [](const ExtrusionEntity *entity, Lines &out) {
        Polylines polylines;
        entity->collect_polylines(polylines);
        append(out, to_lines(polylines));
    };

    Lines anchored;
    for (auto it = src.begin(); it != first_deferred; ++it)
        collect_lines(*it, anchored);

    std::vector<ExtrusionLoop *> unattached;
    for (auto it = first_deferred; it != src.end(); ++it)
        unattached.emplace_back(static_cast<ExtrusionLoop *>(*it));

    // A loop leaning on a loop that is itself anchored is anchored as well, so spread outwards from
    // the anchored loops until no unsupported loop is left touching what was reached.
    const double touch_distance = 1.5 * std::max(perimeter_generator.ext_perimeter_flow.scaled_spacing(),
                                                 perimeter_generator.perimeter_flow.scaled_spacing());
    while (!anchored.empty()) {
        AABBTreeLines::LinesDistancer<Line> distancer{std::move(anchored)};
        anchored.clear();
        for (ExtrusionLoop *&loop : unattached) {
            if (loop == nullptr)
                continue;
            const Points points = loop->as_polyline().points;
            if (std::any_of(points.begin(), points.end(),
                            [&distancer, touch_distance](const Point &point) { return distancer.distance_from_lines<false>(point) < touch_distance; })) {
                collect_lines(loop, anchored);
                loop = nullptr;
            }
        }
    }

    for (ExtrusionLoop *loop : unattached)
        if (loop != nullptr)
            loop->print_after_infill = true;
}

// EdgeSlicer, thin feature notice. Does Fine text lower either width of the thin-feature rule on this layer? Fine detail
// does not act on the first layer (make_paths_params), so there it never does.
bool PerimeterGenerator::fine_text_prints_thinner(coord_t bead_width_0, coord_t bead_width_x) const
{
    if (this->layer_id <= 0)
        return false;
    PrintRegionConfig fine = *this->config;
    fine.fine_detail.value = FineDetailLevel::FineText;
    const Arachne::WideningLimits now  = Arachne::widening_limits(Arachne::make_paths_params(this->layer_id, *object_config, *print_config, this->config),
                                                                  bead_width_0, bead_width_x, layer_height);
    const Arachne::WideningLimits text = Arachne::widening_limits(Arachne::make_paths_params(this->layer_id, *object_config, *print_config, &fine),
                                                                  bead_width_0, bead_width_x, layer_height);
    return text.input_width < now.input_width || text.output_width < now.output_width;
}

void PerimeterGenerator::observe_thin_features(const ExPolygons &outline, const ThinFeatureLimits &limits, int hint,
                                               coord_t bead_width_0, coord_t bead_width_x) const
{
    if (this->thin_features == nullptr)
        return;
    ThinFeatureLayer &layer  = *this->thin_features;
    const size_t      before = layer.skipped.size() + layer.widened.size();
    find_thin_features(outline, limits, layer);
    if (layer.skipped.size() + layer.widened.size() == before)
        return;
    if (hint == 2) {
        layer.can_print_thinner          = true;
        layer.classic_without_thin_walls = true;
    } else if (hint == 1 && this->fine_text_prints_thinner(bead_width_0, bead_width_x))
        layer.can_print_thinner = true;
}

void PerimeterGenerator::process_classic()
{
    group_region_by_fuzzify(*this);

    // other perimeters
    m_mm3_per_mm               		= this->perimeter_flow.mm3_per_mm();
    coord_t perimeter_width         = this->perimeter_flow.scaled_width();
    coord_t perimeter_spacing       = this->perimeter_flow.scaled_spacing();

    // external perimeters
    m_ext_mm3_per_mm           		= this->ext_perimeter_flow.mm3_per_mm();
    coord_t ext_perimeter_width     = this->ext_perimeter_flow.scaled_width();

    coord_t ext_perimeter_spacing   = this->ext_perimeter_flow.scaled_spacing();
    coord_t ext_perimeter_spacing2;
    // Orca: ignore precise_outer_wall if wall_sequence is not InnerOuter
    if(config->precise_outer_wall && config->wall_sequence == WallSequence::InnerOuter)
        ext_perimeter_spacing2 = scaled<coord_t>(0.5f * (this->ext_perimeter_flow.width() + this->perimeter_flow.width()));
    else
        ext_perimeter_spacing2 = scaled<coord_t>(0.5f * (this->ext_perimeter_flow.spacing() + this->perimeter_flow.spacing()));
    
    // overhang perimeters
    m_mm3_per_mm_overhang      		= this->overhang_flow.mm3_per_mm();
    
    // solid infill
    coord_t solid_infill_spacing    = this->solid_infill_flow.scaled_spacing();

    // prepare grown lower layer slices for overhang detection
    if (this->lower_slices != nullptr && this->config->detect_overhang_wall) {
        // We consider overhang any part where the entire nozzle diameter is not supported by the
        // lower layer, so we take lower slices and offset them by half the nozzle diameter used
        // in the current layer
        double nozzle_diameter = nozzle_diameter_for_filament(*this->print_config, unsigned(this->config->wall_filament.value));
        m_lower_slices_polygons = offset(*this->lower_slices, float(scale_(+nozzle_diameter / 2)));
    }
    
    // Calculate the minimum required spacing between two adjacent traces.
    // This should be equal to the nominal flow spacing but we experiment
    // with some tolerance in order to avoid triggering medial axis when
    // some squishing might work. Loops are still spaced by the entire
    // flow spacing; this only applies to collapsing parts.
    // For ext_min_spacing we use the ext_perimeter_spacing calculated for two adjacent
    // external loops (which is the correct way) instead of using ext_perimeter_spacing2
    // which is the spacing between external and internal, which is not correct
    // and would make the collapsing (thus the details resolution) dependent on 
    // internal flow which is unrelated.
    coord_t min_spacing         = coord_t(perimeter_spacing      * (1 - INSET_OVERLAP_TOLERANCE));
    coord_t ext_min_spacing     = coord_t(ext_perimeter_spacing  * (1 - INSET_OVERLAP_TOLERANCE));
    bool    has_gap_fill 		= this->config->gap_infill_speed.values.front() > 0;

    // BBS: this flow is for smaller external perimeter for small area
    coord_t ext_min_spacing_smaller = coord_t(ext_perimeter_spacing * (1 - SMALLER_EXT_INSET_OVERLAP_TOLERANCE));
    this->smaller_ext_perimeter_flow = this->ext_perimeter_flow;
    // BBS: to be checked
    this->smaller_ext_perimeter_flow = this->smaller_ext_perimeter_flow.with_width(SCALING_FACTOR *
        (ext_perimeter_width - 0.5 * SMALLER_EXT_INSET_OVERLAP_TOLERANCE * ext_perimeter_spacing));
    m_ext_mm3_per_mm_smaller_width = this->smaller_ext_perimeter_flow.mm3_per_mm();

    // prepare grown lower layer slices for overhang detection
    m_lower_polygons_series = generate_lower_polygons_series(this->perimeter_flow.width());
    if (ext_perimeter_width == perimeter_width){
        m_external_lower_polygons_series = m_lower_polygons_series;
    } else {
        m_external_lower_polygons_series = generate_lower_polygons_series(this->ext_perimeter_flow.width());
    }
    m_smaller_external_lower_polygons_series = generate_lower_polygons_series(this->smaller_ext_perimeter_flow.width());
    // we need to process each island separately because we might have different
    // extra perimeters for each one
    Surfaces all_surfaces = this->slices->surfaces;

    process_no_bridge(all_surfaces, perimeter_spacing, ext_perimeter_width);
    // BBS: don't simplify too much which influence arc fitting when export gcode if arc_fitting is enabled
    double surface_simplify_resolution = (print_config->enable_arc_fitting && !this->has_fuzzy_skin) ? 0.2 * m_scaled_resolution : m_scaled_resolution;
    //BBS: reorder the surface to reduce the travel time
    ExPolygons surface_exp;
    for (const Surface &surface : all_surfaces)
        surface_exp.push_back(surface.expolygon);
    std::vector<size_t> surface_order = chain_expolygons(surface_exp);
    // ORCA: no one-wall option has a surface to act on without the shell behind it, see
    // has_top_shell_layers() / has_bottom_shell_layers(). Gated here so every use below - including the
    // topmost and first layers - sees the same answer.
    const bool only_one_wall_top         = this->config->only_one_wall_top && has_top_shell_layers(*this->config);
    const bool only_one_wall_first_layer = this->config->only_one_wall_first_layer && has_bottom_shell_layers(*this->config);
    // The first layer is only_one_wall_first_layer's.
    const bool only_one_wall_bottom      = this->config->only_one_wall_bottom && has_bottom_shell_layers(*this->config) && this->lower_slices != nullptr;
    for (size_t order_idx = 0; order_idx < surface_order.size(); order_idx++) {
        const Surface &surface = all_surfaces[surface_order[order_idx]];
        // detect how many perimeters must be generated for this island
        int loop_number = this->config->wall_loops + surface.extra_perimeters - 1;  // 0-indexed loops
        int sparse_infill_density = this->config->sparse_infill_density.value;
        if (this->config->alternate_extra_wall && this->layer_id % 2 == 1 && !m_spiral_vase && sparse_infill_density > 0) // add alternating extra wall
            loop_number++;
        if (this->layer_id == object_config->raft_layers && only_one_wall_first_layer)
            loop_number = 0;
        // Set the topmost layer to be one wall
        const bool open_top = only_one_wall_top && this->has_open_top(surface.expolygon);
        if (loop_number > 0 && only_one_wall_top && this->upper_slices == nullptr && ! open_top)
            loop_number = 0;

        ExPolygons last        = union_ex(surface.expolygon.simplify_p(surface_simplify_resolution));
        // Bambu Studio 2.9.1 (PerimeterGenerator.cpp:941-960): which walls go round a compensated circle.
        // Holes are matched by centroid, as the onion shells keep a circle's centre.
        bool               counter_circle_compensation = surface.counter_circle_compensation && last.size() == 1;
        std::vector<Point> compensation_holes_centers;
        for (int hole_idx : surface.holes_circle_compensation)
            if (hole_idx >= 0 && size_t(hole_idx) < surface.expolygon.holes.size())
                compensation_holes_centers.emplace_back(surface.expolygon.holes[hole_idx].centroid());
        auto is_compensation_hole = [&compensation_holes_centers](const Polygon &hole) {
            if (compensation_holes_centers.empty())
                return false;
            const Point c = hole.centroid();
            return std::any_of(compensation_holes_centers.begin(), compensation_holes_centers.end(),
                               [&c](const Point &item) { return (item - c).cast<double>().norm() < 1000.; });
        };
        ExPolygons gaps;
        ExPolygons top_fills;
        ExPolygons fill_clip;
        // ORCA: only_one_wall_top/bottom, all empty unless this island has a top or bottom surface on this layer. See the
        // post-onion reduction below: the regions to keep clear of inner walls, the space freed by the dropped
        // walls (goes to infill, not left as a void) and the space held by the kept ones (withheld from the fill).
        ExPolygons one_wall_top_region;
        ExPolygons one_wall_bottom_region;
        ExPolygons one_wall_reclaimed;
        Polygons   one_wall_kept_bands;
        bool       apply_one_wall_top = false;
        if (loop_number >= 0) {
            // In case no perimeters are to be generated, loop_number will equal to -1.
            std::vector<PerimeterGeneratorLoops> contours(loop_number+1);    // depth => loops
            std::vector<PerimeterGeneratorLoops> holes(loop_number+1);       // depth => loops
            ThickPolylines thin_walls;
            // we loop one time more than needed in order to find gaps after the last perimeter was applied
            for (int i = 0;; ++ i) {  // outer loop is 0
                // Calculate next onion shell of perimeters.
                ExPolygons offsets;
                ExPolygons offsets_with_smaller_width;
                if (i == 0) {
                    // look for thin walls
                    // EdgeSlicer, Fine detail D4 (a): a region with Fine detail on detects thin walls too.
                    if (FineDetail::classic_thin_walls(*this->config)) {
                        // the minimum thickness of a single loop is:
                        // ext_width/2 + ext_spacing/2 + spacing/2 + width/2
                        offsets = offset2_ex(last,
                            -float(ext_perimeter_width / 2. + ext_min_spacing / 2. - 1),
                            +float(ext_min_spacing / 2. - 1));
                        // the following offset2 ensures almost nothing in @thin_walls is narrower than $min_width
                        // (actually, something larger than that still may exist due to mitering or other causes)
                        coord_t min_width = coord_t(scale_(this->ext_perimeter_flow.nozzle_diameter() / 3));
                        ExPolygons expp = opening_ex(
                            // medial axis requires non-overlapping geometry
                            diff_ex(last, offset(offsets, float(ext_perimeter_width / 2.) + ClipperSafetyOffset)),
                            float(min_width / 2.));
                        // the maximum thickness of our thin wall area is equal to the minimum thickness of a single loop
                        for (ExPolygon &ex : expp)
                            ex.medial_axis(min_width, ext_perimeter_width + ext_perimeter_spacing2, &thin_walls);
                        // EdgeSlicer, thin feature notice: thin-wall lines follow the feature down to nozzle / 3.
                        if (this->thin_features != nullptr)
                            this->observe_thin_features(last, ThinFeatureLimits{ min_width, 0, 2 * ext_perimeter_width }, 0, 0, 0);
                    } else {
                        coord_t ext_perimeter_smaller_width = this->smaller_ext_perimeter_flow.scaled_width();
                        for (const ExPolygon& expolygon : last) {
                            // BBS: judge whether it's narrow but not too long island which is hard to place two line
                            ExPolygons expolys;
                            expolys.push_back(expolygon);
                            ExPolygons offset_result = offset2_ex(expolys,
                                -float(ext_perimeter_width / 2. + ext_min_spacing_smaller / 2.),
                                +float(ext_min_spacing_smaller / 2.));
                            if (offset_result.empty() &&
                                expolygon.area() < (double)(ext_perimeter_width + ext_min_spacing_smaller) * scale_(narrow_loop_length_threshold)) {
                                // BBS: for narrow external loop, use smaller line width
                                // EdgeSlicer, thin feature notice: a narrow island prints from the smaller width up.
                                if (this->thin_features != nullptr)
                                    this->observe_thin_features(ExPolygons{ expolygon }, ThinFeatureLimits{ ext_perimeter_smaller_width, 0, 2 * ext_perimeter_width }, 2, 0, 0);
                                ExPolygons temp_result = offset_ex(expolygon, -float(ext_perimeter_smaller_width / 2.));
                                offsets_with_smaller_width.insert(offsets_with_smaller_width.end(), temp_result.begin(), temp_result.end());
                            }
                            else {
                                //BBS: for not narrow loop, use normal external perimeter line width
                                // EdgeSlicer, thin feature notice: the full external line has to fit.
                                if (this->thin_features != nullptr)
                                    this->observe_thin_features(ExPolygons{ expolygon }, ThinFeatureLimits{ ext_perimeter_width, 0, 2 * ext_perimeter_width }, 2, 0, 0);
                                ExPolygons temp_result = offset_ex(expolygon, -float(ext_perimeter_width / 2.));
                                offsets.insert(offsets.end(), temp_result.begin(), temp_result.end());
                            }
                        }
                    }
                    if (m_spiral_vase && (offsets.size() > 1 || offsets_with_smaller_width.size() > 1)) {
                        // Remove all but the largest area polygon.
                        keep_largest_contour_only(offsets);
                        //BBS
                        if (offsets.empty())
                            //BBS: only have small width loop, then keep the largest in spiral vase mode
                            keep_largest_contour_only(offsets_with_smaller_width);
                        else
                            //BBS: have large area, clean the small width loop
                            offsets_with_smaller_width.clear();
                    }
                } else {
                    //FIXME Is this offset correct if the line width of the inner perimeters differs
                    // from the line width of the infill?
                    coord_t distance = (i == 1) ? ext_perimeter_spacing2 : perimeter_spacing;
                    //BBS
                    //offsets = this->config->thin_walls ?
                        // This path will ensure, that the perimeters do not overfill, as in 
                        // prusa3d/Slic3r GH #32, but with the cost of rounding the perimeters
                        // excessively, creating gaps, which then need to be filled in by the not very 
                        // reliable gap fill algorithm.
                        // Also the offset2(perimeter, -x, x) may sometimes lead to a perimeter, which is larger than
                        // the original.
                        //offset2_ex(last,
                        //        - float(distance + min_spacing / 2. - 1.),
                        //        float(min_spacing / 2. - 1.)) :
                        // If "detect thin walls" is not enabled, this paths will be entered, which 
                        // leads to overflows, as in prusa3d/Slic3r GH #32
                        //offset_ex(last, - float(distance));

                    //BBS: For internal perimeter, we should "enable" thin wall strategy in which offset2 is used to
                    // remove too closed line, so that gap fill can be used for such internal narrow area in following
                    // handling.
                    offsets = offset2_ex(last,
                        -float(distance + min_spacing / 2. - 1.),
                        float(min_spacing / 2. - 1.));
                    // look for gaps
                    if (has_gap_fill)
                        // not using safety offset here would "detect" very narrow gaps
                        // (but still long enough to escape the area threshold) that gap fill
                        // won't be able to fill but we'd still remove from infill area
                        append(gaps, diff_ex(
                            offset(last,    - float(0.5 * distance)),
                            offset(offsets,   float(0.5 * distance + 10))));  // safety offset
                }
                if (offsets.empty() && offsets_with_smaller_width.empty()) {
                    // Store the number of loops actually generated.
                    loop_number = i - 1;
                    // No region left to be filled in.
                    last.clear();
                    break;
                } else if (i > loop_number) {
                    // If i > loop_number, we were looking just for gaps.
                    break;
                }
                {
                    for (const ExPolygon& expolygon : offsets) {
                        // Outer contour may overlap with an inner contour,
                        // inner contour may overlap with another inner contour,
                        // outer contour may overlap with itself.
                        //FIXME evaluate the overlaps, annotate each point with an overlap depth,
                        // compensate for the depth of intersection.
                        contours[i].emplace_back(expolygon.contour, i, true, false, counter_circle_compensation);

                        if (!expolygon.holes.empty()) {
                            holes[i].reserve(holes[i].size() + expolygon.holes.size());
                            for (const Polygon& hole : expolygon.holes)
                                holes[i].emplace_back(hole, i, false, false, is_compensation_hole(hole));
                        }
                    }

                    //BBS: save perimeter loop which use smaller width
                    if (i == 0) {
                        for (const ExPolygon& expolygon : offsets_with_smaller_width) {
                            contours[i].emplace_back(PerimeterGeneratorLoop(expolygon.contour, i, true, true, counter_circle_compensation));
                            if (!expolygon.holes.empty()) {
                                holes[i].reserve(holes[i].size() + expolygon.holes.size());
                                for (const Polygon& hole : expolygon.holes)
                                    holes[i].emplace_back(PerimeterGeneratorLoop(hole, i, false, true, is_compensation_hole(hole)));
                            }
                        }
                    }
                }

                last = std::move(offsets);

                // ORCA: only_one_wall_bottom, before the top reroute below replaces `last`.
                if (i == 0 && i != loop_number && only_one_wall_bottom) {
                    ExPolygons bottom_fills;
                    ExPolygons bottom_fill_clip;
                    this->split_bottom_surfaces(last, bottom_fills, bottom_fill_clip);
                    if (! bottom_fills.empty())
                        one_wall_bottom_region = top_fill_area(bottom_fills, bottom_fill_clip, ext_perimeter_spacing);
                }

                //BBS: refer to superslicer
                //store surface for top infill if only_one_wall_top
                if (i == 0 && i!=loop_number && only_one_wall_top && !surface.is_bridge() && (this->upper_slices != NULL || open_top)) {
                    if (top_fill_replaces_inner_walls(*this->config)) {
                        // ORCA: take the top fill and the keep-out region but leave `last` as the real geometry,
                        // so the onion follows it and the walls over the top are reduced in one step below.
                        ExPolygons non_top_polygons;
                        this->split_top_surfaces(last, top_fills, non_top_polygons, fill_clip);
                        apply_one_wall_top = !top_fills.empty();
                        // Orca #17597: all the top fill covers, not only what split_top_surfaces() counts as top.
                        if (apply_one_wall_top)
                            one_wall_top_region = top_fill_area(top_fills, fill_clip, ext_perimeter_spacing);
                    } else {
                        // Onion the not-top region only, so the remaining walls stop at the top boundary.
                        this->split_top_surfaces(last, top_fills, last, fill_clip);
                    }
                }

                if (i == loop_number && (! has_gap_fill || this->config->sparse_infill_density.value == 0)) {
                	// The last run of this loop is executed to collect gaps for gap fill.
                	// As the gap fill is either disabled or not 
                	break;
                }
            }

            // ORCA: only_one_wall_top / only_one_wall_bottom reduction - drop the inner walls (depth > 0) running over
            // the top or bottom surface and take that space back from the gaps, leaving the surface with the outer wall
            // and its fill. Classic perimeters are closed loops, so a wall can only be kept or dropped whole; one that
            // merely grazes the surface (same tolerance as the Arachne clip) is kept and withheld from the fill instead.
            if (apply_one_wall_top || ! one_wall_bottom_region.empty()) {
                const ExPolygons  one_wall_region   = one_wall_top_region.empty()    ? one_wall_bottom_region :
                                                      one_wall_bottom_region.empty() ? one_wall_top_region :
                                                                                       union_ex(one_wall_top_region, one_wall_bottom_region);
                const BoundingBox top_region_bbox   = get_extents(one_wall_region).inflated(SCALED_EPSILON);
                const double      grazing_tolerance = 2. * double(perimeter_width);
                // The band a wall covers, taken around its centerline so the orientation of holes does not matter.
                auto wall_band = [perimeter_spacing](const Polygon &poly) {
                    Polygon centerline = poly;
                    centerline.make_counter_clockwise();
                    return diff(offset(centerline, float(perimeter_spacing) / 2.f),
                                offset(centerline, -float(perimeter_spacing) / 2.f));
                };
                Polygons dropped_wall_bands;
                auto reduce_over_top = [&](PerimeterGeneratorLoops &loops) {
                    loops.erase(std::remove_if(loops.begin(), loops.end(), [&](const PerimeterGeneratorLoop &loop) {
                        if (! get_extents(loop.polygon).overlap(top_region_bbox))
                            return false; // too far from the top to run over it
                        const Polyline centerline = loop.polygon.split_at_first_point();
                        const double   over       = over_top_length(centerline, one_wall_region, top_region_bbox);
                        if (over <= 0.)
                            return false; // no part of the wall runs over the top
                        // A wall wholly over the top goes. One that merely grazes it is kept whole, its footprint
                        // withheld from the top fill instead of slitting the loop open.
                        if (over < loop.polygon.length() - double(SCALED_EPSILON) && over < grazing_tolerance) {
                            append(one_wall_kept_bands, wall_band(loop.polygon));
                            return false;
                        }
                        append(dropped_wall_bands, wall_band(loop.polygon));
                        return true;
                    }), loops.end());
                };
                for (int d = 1; d <= loop_number; ++ d) {
                    reduce_over_top(contours[d]);
                    reduce_over_top(holes[d]);
                }
                if (! gaps.empty())
                    gaps = diff_ex(gaps, one_wall_region);
                if (! dropped_wall_bands.empty())
                    // ORCA: rounding leaves hairline gaps between the bands of neighbouring walls, which would split the infill.
                    one_wall_reclaimed = diff_ex(union_safety_offset(dropped_wall_bands), one_wall_region);
            }

            // nest loops: holes first
            for (int d = 0; d <= loop_number; ++ d) {
                PerimeterGeneratorLoops &holes_d = holes[d];
                // loop through all holes having depth == d
                for (int i = 0; i < (int)holes_d.size(); ++ i) {
                    const PerimeterGeneratorLoop &loop = holes_d[i];
                    // find the hole loop that contains this one, if any
                    for (int t = d + 1; t <= loop_number; ++ t) {
                        for (int j = 0; j < (int)holes[t].size(); ++ j) {
                            PerimeterGeneratorLoop &candidate_parent = holes[t][j];
                            if (candidate_parent.polygon.contains(loop.polygon.first_point())) {
                                candidate_parent.children.push_back(loop);
                                holes_d.erase(holes_d.begin() + i);
                                -- i;
                                goto NEXT_LOOP;
                            }
                        }
                    }
                    // if no hole contains this hole, find the contour loop that contains it
                    for (int t = loop_number; t >= 0; -- t) {
                        for (int j = 0; j < (int)contours[t].size(); ++ j) {
                            PerimeterGeneratorLoop &candidate_parent = contours[t][j];
                            if (candidate_parent.polygon.contains(loop.polygon.first_point())) {
                                candidate_parent.children.push_back(loop);
                                holes_d.erase(holes_d.begin() + i);
                                -- i;
                                goto NEXT_LOOP;
                            }
                        }
                    }
                    NEXT_LOOP: ;
                }
            }
            // nest contour loops
            for (int d = loop_number; d >= 1; -- d) {
                PerimeterGeneratorLoops &contours_d = contours[d];
                // loop through all contours having depth == d
                for (int i = 0; i < (int)contours_d.size(); ++ i) {
                    const PerimeterGeneratorLoop &loop = contours_d[i];
                    // find the contour loop that contains it
                    for (int t = d - 1; t >= 0; -- t) {
                        for (size_t j = 0; j < contours[t].size(); ++ j) {
                            PerimeterGeneratorLoop &candidate_parent = contours[t][j];
                            if (candidate_parent.polygon.contains(loop.polygon.first_point())) {
                                candidate_parent.children.push_back(loop);
                                contours_d.erase(contours_d.begin() + i);
                                -- i;
                                goto NEXT_CONTOUR;
                            }
                        }
                    }
                    NEXT_CONTOUR: ;
                }
            }
            // at this point, all loops should be in contours[0]
            bool steep_overhang_contour = false;
            bool steep_overhang_hole    = false;
            const WallDirection wall_direction = config->wall_direction;
            if (wall_direction != WallDirection::Auto) {
                // Skip steep overhang detection if wall direction is specified
                steep_overhang_contour = true;
                steep_overhang_hole    = true;
            }
            ExtrusionEntityCollection entities = traverse_loops(*this, contours.front(), thin_walls, steep_overhang_contour, steep_overhang_hole);
            // All walls are counter-clockwise initially, so we don't need to reorient it if that's what we want
            if (wall_direction != WallDirection::CounterClockwise) {
                reorient_perimeters(entities, steep_overhang_contour, steep_overhang_hole,
                                    // Reverse internal only if the wall direction is auto
                                    this->config->overhang_reverse_internal_only && wall_direction == WallDirection::Auto);
            }

            // if brim will be printed, reverse the order of perimeters so that
            // we continue inwards after having finished the brim
            bool is_outer_wall_first = this->config->wall_sequence == WallSequence::OuterInner;
            if (is_outer_wall_first || this->outer_walls_first_for_brim())
                entities.reverse();
            // Orca: sandwich mode. Apply after 1st layer.
            // Edge: keep the offset_layers sandwich gate (Orca #16421's classic thin-wall-hole skip is not ported).
            else if ((this->config->wall_sequence == WallSequence::InnerOuterInner) && layer_id > 0 && !this->config->offset_layers){
                entities.reverse(); // reverse all entities - order them from external to internal
                if(entities.entities.size()>2){ // 3 walls minimum needed to do inner outer inner ordering
                    int position = 0; // index to run the re-ordering for multiple external perimeters in a single island.
                    int arr_i, arr_j = 0;    // indexes to run through the walls in the for loops
                    int outer, first_internal, second_internal, max_internal, current_perimeter; // allocate index values
                    
                    // Initiate reorder sequence to bring any index 1 (first internal) perimeters ahead of any second internal perimeters
                    // Leaving these out of order will result in print defects on the external wall as they will be extruded prior to any
                    // external wall. To do the re-ordering, we are creating two extrusion arrays - reordered_extrusions which will contain
                    // the reordered extrusions and skipped_extrusions will contain the ones that were skipped in the scan
                    ExtrusionEntityCollection reordered_extrusions, skipped_extrusions;
                    bool found_second_internal = false; // helper variable to indicate the start of a new island
                    
                    for(auto extrusion_to_reorder : entities.entities){ //scan the perimeters to reorder
                        switch (extrusion_to_reorder->inset_idx) {
                            case 0: // external perimeter
                                if(found_second_internal){ //new island - move skipped extrusions to reordered array
                                    for(auto extrusion_skipped : skipped_extrusions)
                                        reordered_extrusions.append(*extrusion_skipped);
                                    skipped_extrusions.clear();
                                }
                                reordered_extrusions.append(*extrusion_to_reorder);
                                break;
                            case 1: // first internal perimeter
                                reordered_extrusions.append(*extrusion_to_reorder);
                                break;
                            default: // second internal+ perimeter -> put them in the skipped extrusions array
                                skipped_extrusions.append(*extrusion_to_reorder);
                                found_second_internal = true;
                                break;
                        }
                    }
                    if(entities.entities.size()>reordered_extrusions.size()){
                        // we didnt find any more islands, so lets move the remaining skipped perimeters to the reordered extrusions list.
                        for(auto extrusion_skipped : skipped_extrusions)
                            reordered_extrusions.append(*extrusion_skipped);
                        skipped_extrusions.clear();
                    }
                    
                    // Now start the sandwich mode wall re-ordering using the reordered_extrusions as the basis
                    // scan to find the external perimeter, first internal, second internal and last perimeter in the island.
                    // We then advance the position index to move to the second "island" and continue until there are no more
                    // perimeters left.
                    while (position < reordered_extrusions.size()) {
                        outer = first_internal = second_internal = current_perimeter = -1; // initialise all index values to -1
                        max_internal = reordered_extrusions.size()-1; // initialise the maximum internal perimeter to the last perimeter on the extrusion list
                        // run through the walls to get the index values that need re-ordering until the first one for each
                        // is found. Start at "position" index to enable the for loop to iterate for multiple external
                        // perimeters in a single island
                        for (arr_i = position; arr_i < reordered_extrusions.size(); ++arr_i) {
                            switch (reordered_extrusions.entities[arr_i]->inset_idx) {
                                case 0: // external perimeter
                                    if (outer == -1)
                                        outer = arr_i;
                                    break;
                                case 1: // first internal wall
                                    if (first_internal==-1 && arr_i>outer && outer!=-1){
                                        first_internal = arr_i;
                                    }
                                    break;
                                case 2: // second internal wall
                                    if (second_internal == -1 && arr_i > first_internal && outer!=-1){
                                        second_internal = arr_i;
                                    }
                                    break;
                            }
                            if(outer >-1 && first_internal>-1 && second_internal>-1 && reordered_extrusions.entities[arr_i]->inset_idx == 0){ // found a new external perimeter after we've found all three perimeters to re-order -> this means we entered a new island.
                                arr_i=arr_i-1; //step back one perimeter
                                max_internal = arr_i; // new maximum internal perimeter is now this as we have found a new external perimeter, hence a new island.
                                break; // exit the for loop
                            }
                        }
                    
                        if (outer > -1 && first_internal > -1 && second_internal > -1) { // found perimeters to re-order?
                            ExtrusionEntityCollection inner_outer_extrusions; // temporary collection to hold extrusions for reordering
            
                            for (arr_j = max_internal; arr_j >=position; --arr_j){ // go inside out towards the external perimeter (perimeters in reverse order) and store all internal perimeters until the first one identified with inset index 2
                                if(arr_j >= second_internal){
                                    inner_outer_extrusions.append(*reordered_extrusions.entities[arr_j]);
                                    current_perimeter++;
                                }
                            }
                            
                            for (arr_j = position; arr_j < second_internal; ++arr_j){ // go outside in and map the remaining perimeters (external and first internal wall(s)) using the outside in wall order
                                inner_outer_extrusions.append(*reordered_extrusions.entities[arr_j]);
                            }
                            
                            for(arr_j = position; arr_j <= max_internal; ++arr_j) // replace perimeter array with the new re-ordered array
                                entities.replace(arr_j, *inner_outer_extrusions.entities[arr_j-position]);
                        } else
                            break;
                        // go to the next perimeter from the current position to continue scanning for external walls in the same island
                        position = arr_i + 1;
                    }
                }
            }
            // Ultra: offset layers - the raised (odd) walls have to be laid down after the flat
            // ones they lean on, which is the rule the Arachne path applies to its ordered
            // extrusions. A stable partition rather than a sort, so whichever wall order was
            // chosen above survives inside each of the two groups; an entity with no wall index
            // (a thin wall) was never raised, so it belongs with the flat group.
            if (this->config->offset_layers)
                std::stable_partition(entities.entities.begin(), entities.entities.end(),
                                      [](const ExtrusionEntity *entity) {
                                          return entity->inset_idx < 0 || entity->inset_idx % 2 == 0;
                                      });

            defer_unsupported_loops(*this, entities);

            // append perimeters for this slice as a collection
            if (! entities.empty())
                this->loops->append(entities);

        } // for each loop of an island

        // fill gaps
        if (! gaps.empty()) { // collapse
            // ORCA: Use the smaller width as the lower bound to avoid overestimating safe overlap
            double min = 0.2 * std::min(perimeter_width, ext_perimeter_width) * (1 - INSET_OVERLAP_TOLERANCE);
            double max = 2. * perimeter_spacing;
            ExPolygons gaps_ex = diff_ex(
                //FIXME offset2 would be enough and cheaper.
                opening_ex(gaps, float(min / 2.)),
                offset2_ex(gaps, - float(max / 2.), float(max / 2. + ClipperSafetyOffset)));
            ThickPolylines polylines;
            for (ExPolygon& ex : gaps_ex) {
                //BBS: Use DP simplify to avoid duplicated points and accelerate medial-axis calculation as well.
                ex.douglas_peucker(surface_simplify_resolution);
                ex.medial_axis(min, max, &polylines);
            }

#ifdef GAPS_OF_PERIMETER_DEBUG_TO_SVG
            {
                static int irun = 0;
                BoundingBox bbox_svg;
                bbox_svg.merge(get_extents(gaps_ex));
                {
                    std::stringstream stri;
                    stri << "debug_gaps_ex_" << irun << ".svg";
                    SVG svg(stri.str(), bbox_svg);
                    svg.draw(to_polylines(gaps_ex), "blue", 0.5);
                    svg.Close();
                }
                ++ irun;
            }
#endif
            // SoftFever: filter out tiny gap fills
            polylines.erase(std::remove_if(polylines.begin(), polylines.end(),
                [&](const ThickPolyline& p) {
                    return p.length() < scale_(config->filter_out_gap_fill.value);
                }), polylines.end());


            if (! polylines.empty()) {
				ExtrusionEntityCollection gap_fill;
				variable_width(polylines, erGapFill, this->solid_infill_flow, gap_fill.entities);
                /*  Make sure we don't infill narrow parts that are already gap-filled
                    (we only consider this surface's gaps to reduce the diff() complexity).
                    Growing actual extrusions ensures that gaps not filled by medial axis
                    are not subtracted from fill surfaces (they might be too short gaps
                    that medial axis skips but infill might join with other infill regions
                    and use zigzag).  */
                //FIXME Vojtech: This grows by a rounded extrusion width, not by line spacing,
                // therefore it may cover the area, but no the volume.
                Polygons gap_fill_covered = gap_fill.polygons_covered_by_width(10.f);
                last = diff_ex(last, gap_fill_covered);
                if (! one_wall_reclaimed.empty())
                    one_wall_reclaimed = diff_ex(one_wall_reclaimed, gap_fill_covered);
                this->gap_fill->append(std::move(gap_fill.entities));

			}
        }

        // create one more offset to be used as boundary for fill
        // we offset by half the perimeter spacing (to get to the actual infill boundary)
        // and then we offset back and forth by half the infill spacing to only consider the
        // non-collapsing regions
        coord_t inset = 
            (loop_number < 0) ? 0 :
            (loop_number == 0) ?
                // one loop
                ext_perimeter_spacing / 2 :
                // two or more loops?
                perimeter_spacing / 2;
        
        // only apply infill overlap if we actually have one perimeter
        coord_t infill_peri_overlap = 0;
        coord_t top_infill_peri_overlap = 0;
        if (inset > 0) {
            if(this->layer_id == 0 || this->upper_slices == nullptr){
                infill_peri_overlap = coord_t(scale_(this->config->top_bottom_infill_wall_overlap.get_abs_value(unscale<double>(inset + solid_infill_spacing / 2))));
                // The rest of the last layer, next to an open top.
                if (open_top && this->upper_slices == nullptr)
                    top_infill_peri_overlap = infill_peri_overlap;
            }else{
                infill_peri_overlap = coord_t(scale_(this->config->infill_wall_overlap.get_abs_value(unscale<double>(inset + solid_infill_spacing / 2))));
                top_infill_peri_overlap = coord_t(scale_(this->config->top_bottom_infill_wall_overlap.get_abs_value(unscale<double>(inset + solid_infill_spacing / 2))));
            }
            inset -= infill_peri_overlap;
        }
        // simplify infill contours according to resolution
        Polygons pp;
        for (ExPolygon &ex : last)
            ex.simplify_p(m_scaled_resolution, &pp);
        ExPolygons not_filled_exp = union_ex(pp);
        // collapse too narrow infill areas
        coord_t min_perimeter_infill_spacing = coord_t(solid_infill_spacing * (1. - INSET_OVERLAP_TOLERANCE));

        ExPolygons infill_exp = offset2_ex(
            not_filled_exp,
            float(-inset - min_perimeter_infill_spacing / 2.),
            float(min_perimeter_infill_spacing / 2.));
        // append infill areas to fill_surfaces
        //if any top_fills, grow them by ext_perimeter_spacing/2 to have the real un-anchored fill
        ExPolygons top_infill_exp = top_fill_area(top_fills, fill_clip, ext_perimeter_spacing);
        // ORCA: only_one_wall_top - route the top fill around the walls kept despite grazing the top.
        if (!one_wall_kept_bands.empty())
            top_infill_exp = diff_ex(top_infill_exp, one_wall_kept_bands);
        if (!top_fills.empty()) {
            infill_exp = union_ex(infill_exp, offset_ex(top_infill_exp, double(top_infill_peri_overlap)));
        }
        // ORCA: only_one_wall_bottom - the same for the bottom fill, with the top/bottom overlap in either branch above.
        ExPolygons bottom_infill_exp = one_wall_kept_bands.empty() ? one_wall_bottom_region : diff_ex(one_wall_bottom_region, one_wall_kept_bands);
        if (!bottom_infill_exp.empty()) {
            const coord_t bottom_infill_peri_overlap = (this->layer_id == 0 || this->upper_slices == nullptr) ? infill_peri_overlap : top_infill_peri_overlap;
            infill_exp = union_ex(infill_exp, offset_ex(bottom_infill_exp, double(bottom_infill_peri_overlap)));
        }
        // ORCA: what the top and bottom fills do not cover of the dropped walls goes to infill.
        if (!one_wall_reclaimed.empty())
            infill_exp = union_ex(infill_exp, one_wall_reclaimed);
        this->fill_surfaces->append(infill_exp, stInternal);

        apply_extra_perimeters(infill_exp, surface.expolygon);

        // BBS: get the no-overlap infill expolygons
        {
            ExPolygons polyWithoutOverlap;
            if (min_perimeter_infill_spacing / 2 > infill_peri_overlap)
                polyWithoutOverlap = offset2_ex(
                    not_filled_exp,
                    float(-inset - min_perimeter_infill_spacing / 2.),
                    float(min_perimeter_infill_spacing / 2 - infill_peri_overlap));
            else
                polyWithoutOverlap = offset_ex(
                    not_filled_exp,
                    double(-inset - infill_peri_overlap));
            if (!top_fills.empty())
                polyWithoutOverlap = union_ex(polyWithoutOverlap, top_infill_exp);
            if (!bottom_infill_exp.empty())
                polyWithoutOverlap = union_ex(polyWithoutOverlap, bottom_infill_exp);
            if (!one_wall_reclaimed.empty())
                polyWithoutOverlap = union_ex(polyWithoutOverlap, one_wall_reclaimed);
            this->fill_no_overlap->insert(this->fill_no_overlap->end(), polyWithoutOverlap.begin(), polyWithoutOverlap.end());
        }

    } // for each island
}

//BBS:
void PerimeterGenerator::add_infill_contour_for_arachne( ExPolygons        infill_contour,
                                                         int                loops,
                                                         coord_t            ext_perimeter_spacing,
                                                         coord_t            perimeter_spacing,
                                                         coord_t            min_perimeter_infill_spacing,
                                                         coord_t            spacing,
                                                         bool               is_inner_part)
{
    if( offset_ex(infill_contour, -float(spacing / 2.)).empty() )
    {
        infill_contour.clear(); // Infill region is too small, so let's filter it out.
    }

    // create one more offset to be used as boundary for fill
    // we offset by half the perimeter spacing (to get to the actual infill boundary)
    // and then we offset back and forth by half the infill spacing to only consider the
    // non-collapsing regions
    coord_t insert = (loops < 0) ? 0: ext_perimeter_spacing;
    if (is_inner_part || loops > 0)
        insert = perimeter_spacing;

    insert = coord_t(scale_(this->config->infill_wall_overlap.get_abs_value(unscale<double>(insert))));

    Polygons inner_pp;
    for (ExPolygon &ex : infill_contour)
        ex.simplify_p(m_scaled_resolution, &inner_pp);

    this->fill_surfaces->append(offset2_ex(union_ex(inner_pp), float(-min_perimeter_infill_spacing / 2.), float(insert + min_perimeter_infill_spacing / 2.)), stInternal);

    append(*this->fill_no_overlap, offset2_ex(union_ex(inner_pp), float(-min_perimeter_infill_spacing / 2.), float(+min_perimeter_infill_spacing / 2.)));
}

bool counterbore_outline_is_convex(const Polygon &outline)
{
    const Points &points = outline.points;
    const size_t  count  = points.size();
    if (count < 3)
        return false;
    for (size_t i = 0; i < count; ++i) {
        const Vec2d a = points[(i + count - 1) % count].cast<double>();
        const Vec2d b = points[i].cast<double>();
        const Vec2d c = points[(i + 1) % count].cast<double>();
        // Twice the area of the corner's triangle: over the length of its far side, how far the corner stands off
        // that side.
        if (cross2(Vec2d(b - a), Vec2d(c - b)) < -double(SCALED_EPSILON) * (c - a).norm())
            return false;
    }
    return true;
}

// Counterbore hole bridging: of the areas of a region that have nothing under them, those with one of the region's
// holes on their edge. A counterbore printed wide end down is a hole that narrows from the layer below: on the first
// layer of its narrow part what has nothing under it lies round the narrow hole. An area with no hole on its edge is
// an overhang or a bridge of another kind (a deck across two posts, a table top), whatever holes the region has
// elsewhere, and is not for process_no_bridge.
static ExPolygons unsupported_with_a_hole_on_the_edge(ExPolygons unsupported, const Polygons &holes)
{
    if (unsupported.empty() || holes.empty())
        return {};
    // A hole within this of an area is on its edge.
    const float touching = float(scale_(0.01));
    Polygons    plugs;
    plugs.reserve(holes.size());
    for (Polygon hole : holes) {
        hole.make_counter_clockwise();
        plugs.emplace_back(std::move(hole));
    }
    const Polygons beside = offset(plugs, touching);
    unsupported.erase(std::remove_if(unsupported.begin(), unsupported.end(),
                                     [&beside](const ExPolygon &area) { return intersection_ex(ExPolygons{area}, beside).empty(); }),
                      unsupported.end());
    return unsupported;
}

// Orca: sacrificial bridge layer algorithm ported from SuperSlicer
void PerimeterGenerator::process_no_bridge(Surfaces& all_surfaces, coord_t perimeter_spacing, coord_t ext_perimeter_width)
{

    if (this->config->counterbore_hole_bridging == chbNone)
        return; // return if counterbore hole is not enabled

    //store surface for bridge infill to avoid unsupported perimeters (but the first one, this one is always good)
    if (this->lower_slices != NULL && !this->lower_slices->empty()) {
        const coordf_t bridged_infill_margin = scale_(BRIDGE_INFILL_MARGIN);

        for (size_t surface_idx = 0; surface_idx < all_surfaces.size(); surface_idx++) {
            Surface* surface = &all_surfaces[surface_idx];
            ExPolygons last = { surface->expolygon };
            //compute our unsupported surface
            ExPolygons unsupported = diff_ex(last, *this->lower_slices, ApplySafetyOffset::Yes);
            if (!unsupported.empty()) {
                //remove small overhangs
                ExPolygons unsupported_filtered = opening_ex(unsupported, perimeter_spacing);
                // Keep only what a hole of this region borders: asking whether the region has a hole anywhere
                // (below) took any bridge or overhang of a region with a hole in it for a counterbore.
                unsupported_filtered = unsupported_with_a_hole_on_the_edge(std::move(unsupported_filtered), surface->expolygon.holes);

                if (!unsupported_filtered.empty()) {
                    //to_draw.insert(to_draw.end(), last.begin(), last.end());
                    //extract only the useful part of the lower layer. The safety offset is really needed here.
                    ExPolygons support = diff_ex(last, unsupported, ApplySafetyOffset::Yes);
                    if (!unsupported.empty()) {
                        //only consider the part that can be bridged (really, by the bridge algorithm)
                        //first, separate into islands (ie, each ExPlolygon)
                        int numploy = 0;
                        //only consider the bottom layer that intersect unsupported, to be sure it's only on our island.
                        ExPolygonCollection lower_island(support);
                        //a detector per island
                        ExPolygons bridgeable;
                        for (ExPolygon unsupported : unsupported_filtered) {
                            BridgeDetector detector{ unsupported,
                                                    lower_island.expolygons,
                                                    perimeter_spacing / 4}; // Use a finer BridgeDetector. This affects coverage resolution, not extrusion spacing.
                            // ORCA: Relative/Align Bridge Angle
                            const double custom_angle_deg = this->config->bridge_angle.value;
                            const bool   relative_angle   = this->config->relative_bridge_angle.value;
                            const double detect_angle_rad = (custom_angle_deg > 0.0 && !relative_angle)
                                ? Geometry::deg2rad(custom_angle_deg) +
                                      (this->config->align_infill_direction_to_model ? this->m_model_rotation_rad : 0.0)
                                : 0.0;
                            if (detector.detect_angle(detect_angle_rad))
                                expolygons_append(bridgeable, union_ex(detector.coverage(-1, true)));
                        }
                        if (!bridgeable.empty() && !surface->expolygon.holes.empty()) { // keep out if cannot be bridged or no holes to bridge
                            const coordf_t bridge_anchor_offset = std::min({bridged_infill_margin, coordf_t(perimeter_spacing), coordf_t(ext_perimeter_width)});

                            // Handle filled vs partial counterbore bridging modes.
                            if (this->config->counterbore_hole_bridging.value == chbFilled) {
                                unsupported_filtered = offset_ex(unsupported_filtered, -perimeter_spacing);  // shrink it to survive the strict bridge-candidate filter

                                //we bridge everything, even the not-bridgeable bits
                                for (size_t i = 0; i < unsupported_filtered.size();) {
                                    ExPolygon& poly_unsupp = *(unsupported_filtered.begin() + i);
                                    Polygons contour_simplified = poly_unsupp.contour.simplify(perimeter_spacing);
                                    ExPolygon poly_unsupp_bigger = poly_unsupp;
                                    Polygons contour_bigger = offset(poly_unsupp_bigger.contour, bridged_infill_margin);
                                    if (contour_bigger.size() == 1) poly_unsupp_bigger.contour = contour_bigger[0];

                                    //check convex, has some bridge, not overhang
                                    if (contour_simplified.size() == 1 && contour_bigger.size() == 1 && counterbore_outline_is_convex(contour_simplified[0])
                                        && intersection_ex(bridgeable, ExPolygons{ poly_unsupp }).size() > 0
                                        && diff_ex(ExPolygons{ poly_unsupp_bigger }, union_ex(last, offset_ex(bridgeable, bridged_infill_margin + perimeter_spacing / 2)), ApplySafetyOffset::Yes).size() == 0
                                    ) {
                                        //ok, keep it
                                        i++;
                                    } else {
                                        unsupported_filtered.erase(unsupported_filtered.begin() + i);
                                    }
                                }

                                unsupported_filtered = offset_ex(unsupported_filtered, perimeter_spacing + bridge_anchor_offset); // restore it back to its original size and add anchor
                                unsupported_filtered = intersection_ex(last, unsupported_filtered); // clamp to the original surface, to avoid creating new unsupported areas

                                for (ExPolygon& expol : unsupported_filtered) {
                                    // Remove holes that need sacrificial fill, but keep holes
                                    // whose wall is already supported by the lower layer.
                                    const float hole_wall_width = float(ext_perimeter_width / 2);
                                    for (size_t hole_idx = 0; hole_idx < expol.holes.size();) {
                                        Polygon hole_area_contour = expol.holes[hole_idx];
                                        hole_area_contour.make_counter_clockwise();

                                        const ExPolygons hole_area = { ExPolygon(hole_area_contour) };
                                        ExPolygons hole_wall_area = diff_ex(
                                            offset_ex(hole_area_contour, hole_wall_width),
                                            hole_area,
                                            ApplySafetyOffset::Yes);
                                        hole_wall_area = intersection_ex(hole_wall_area, ExPolygons{ expol }, ApplySafetyOffset::Yes);
                                        if (!hole_wall_area.empty() &&
                                            intersection_ex(hole_wall_area, *this->lower_slices, ApplySafetyOffset::Yes).empty())
                                            expol.holes.erase(expol.holes.begin() + hole_idx);
                                            // After erase(), the next hole shifts into the same index. So hole_idx
                                            // must not be incremented, otherwise the next hole would be skipped.
                                        else
                                            ++hole_idx; // keep this hole, it won't be bridged, so we need to keep it as a hole
                                    }

                                    //detect inside volume
                                    for (size_t surface_idx_other = 0; surface_idx_other < all_surfaces.size(); surface_idx_other++) {
                                        if (surface_idx == surface_idx_other) continue;
                                        if (intersection_ex(ExPolygons() = { expol }, ExPolygons() = { all_surfaces[surface_idx_other].expolygon }).size() > 0) {
                                            //this means that other_surf was inside an expol holes
                                            //as we removed them, we need to add a new one
                                            ExPolygons new_poly = offset2_ex(ExPolygons{ all_surfaces[surface_idx_other].expolygon }, double(-bridged_infill_margin - perimeter_spacing), double(perimeter_spacing));
                                            if (new_poly.size() == 1) {
                                                all_surfaces[surface_idx_other].expolygon = new_poly[0];
                                                expol.holes.push_back(new_poly[0].contour);
                                                expol.holes.back().make_clockwise();
                                            } else {
                                                for (size_t idx = 0; idx < new_poly.size(); idx++) {
                                                    Surface new_surf = all_surfaces[surface_idx_other];
                                                    new_surf.expolygon = new_poly[idx];
                                                    all_surfaces.push_back(new_surf);
                                                    expol.holes.push_back(new_poly[idx].contour);
                                                    expol.holes.back().make_clockwise();
                                                }
                                                all_surfaces.erase(all_surfaces.begin() + surface_idx_other);
                                                if (surface_idx_other < surface_idx) {
                                                    surface_idx--;
                                                    surface = &all_surfaces[surface_idx];
                                                }
                                                surface_idx_other--;
                                            }
                                        }
                                    }
                                }
                                //TODO: add other polys as holes inside this one (-margin)
                            } else { // if(this->config->counterbore_hole_bridging.value == chbBridges)
                                // Orca: Partial counterbore bridging is mask-based. Preserve the supported
                                // remainder and use simplified BridgeDetector coverage to derive the
                                // bridgeable counterbore span. The span is grown from supported material,
                                // shrunk back, stripped from the remaining normal surface, and expanded back.
                                // It is then prevented from intruding deeper into it than the explicit anchor overlap.
                                // Finally, add the allowed anchor band from it then remove the
                                // narrow hole-side wall contact, which must remain unbridgeable.

                                const ExPolygons remaining = diff_ex(last, unsupported_filtered, ApplySafetyOffset::Yes);

                                ExPolygons bridgeable_filtered;

                                for (ExPolygon& poly : bridgeable) {
                                    poly.simplify(perimeter_spacing, &bridgeable_filtered);
                                }
                                bridgeable_filtered = opening_ex(bridgeable_filtered, ext_perimeter_width);

                                // Get rid of coarseness of the resulted bridgeable area by using the original supported area as reference.
                                // This is to avoid keeping tiny bridgeable areas that are far from the supported area, or protrude into it.
                                bridgeable_filtered = union_ex(offset_ex(remaining, perimeter_spacing), bridgeable_filtered);
                                bridgeable_filtered = offset_ex(bridgeable_filtered, -perimeter_spacing);
                                bridgeable_filtered = diff_ex(bridgeable_filtered, remaining, ApplySafetyOffset::Yes);
                                bridgeable_filtered = opening_ex(bridgeable_filtered, ext_perimeter_width / 2); // filter noise from the diff_ex
                                bridgeable_filtered = offset_ex(bridgeable_filtered, perimeter_spacing);  // restore the size to the original bridgeable area
                                // Safety measure: Keep the bridge mask from intruding deeper into the
                                // supported anchor region than the explicit anchor overlap.
                                bridgeable_filtered = diff_ex(bridgeable_filtered, offset_ex(remaining, -bridge_anchor_offset));

                                ExPolygons bridge_anchor_areas = intersection_ex(remaining, offset_ex(unsupported_filtered, bridge_anchor_offset));
                                unsupported_filtered = union_ex(bridgeable_filtered, bridge_anchor_areas); // add bridge anchor
                                unsupported_filtered = opening_ex(unsupported_filtered, bridge_anchor_offset); // remove anchor area from hole-side walls, it must remain unbridgeable

                                // update 'last' only if we have a valid bridgeable area, otherwise we will lose the original unsupported area
                                if (!unsupported_filtered.empty())
                                    last = remaining;
                                // TODO: Fix the case with thin outer walls around the bridge (1~2 walls) where classic wall
                                // might generate two walls in a tiny space or non at all if "Detect thin walls" is not activated
                            }
                        } else {
                            unsupported_filtered.clear();
                        }
                    }

                    if (!unsupported_filtered.empty()) {

                        //add this directly to the infill list.
                        // this will avoid to throw wrong offsets into a good polygons
                        this->fill_surfaces->append(
                            unsupported_filtered,
                            stInternal);

                        // store the results
                        last = diff_ex(last, unsupported_filtered, ApplySafetyOffset::Yes);
                        //remove "thin air" polygons (note: it assumes that all polygons below will be extruded)
                        for (int i = 0; i < last.size(); i++) {
                            if (intersection_ex(support, ExPolygons() = { last[i] }).empty()) {
                                this->fill_surfaces->append(
                                    ExPolygons() = { last[i] },
                                    stInternal);
                                last.erase(last.begin() + i);
                                i--;
                            }
                        }
                    }
                }
            }
            if (last.size() == 0) {
                all_surfaces.erase(all_surfaces.begin() + surface_idx);
                surface_idx--;
            } else {
                surface->expolygon = last[0];
                for (size_t idx = 1; idx < last.size(); idx++) {
                    all_surfaces.emplace_back(*surface, last[idx]);
                }
            }
        }
    }
}

// ORCA:
// Inner Outer Inner wall ordering mode perimeter order optimisation functions

// Whether two Arachne lines touch: somewhere the gap between their centrelines is no more than the
// touching distance there. Each junction of one line is measured against the segments of the other,
// both ways, and the search stops at the first spot that touches.
// Arachne varies line width to fill the region (e.g. the odd centre line of a narrow wall is wider
// than nominal), so the touching distance is half the combined width at the closest points, not the
// nominal spacing. Widths are taken locally so a line widened in one place (a wedge tip, a wall
// transition) does not count as touching where it passes close to other perimeters. min_threshold keeps
// the nominal spacing threshold as the lower bound.
static bool arachne_lines_touch(const Arachne::ExtrusionLine &a, const Arachne::ExtrusionLine &b, double min_threshold)
{
    auto one_way = [min_threshold](const Arachne::ExtrusionLine &from, const Arachne::ExtrusionLine &to) {
        for (const Arachne::ExtrusionJunction &j : from.junctions) {
            const Vec2d p = j.p.cast<double>();
            for (size_t k = 0; k + 1 < to.junctions.size(); ++k) {
                const Arachne::ExtrusionJunction &j0 = to.junctions[k];
                const Arachne::ExtrusionJunction &j1 = to.junctions[k + 1];
                const Vec2d  s0  = j0.p.cast<double>();
                const Vec2d  seg = j1.p.cast<double>() - s0;
                const double l2  = seg.squaredNorm();
                const double t   = l2 > 0. ? std::clamp((p - s0).dot(seg) / l2, 0., 1.) : 0.;
                const double w   = double(j0.w) + t * double(j1.w - j0.w); // width of `to` at the closest point
                const double touch_distance = std::max(min_threshold, 0.5 * (double(j.w) + w));
                if ((s0 + t * seg - p).norm() <= touch_distance)
                    return true;
            }
        }
        return false;
    };
    return one_way(a, b) || one_way(b, a);
}

// ORCA: only_one_wall_top without top surface expansion generates the inner walls between the outer walls and the top
// surface, numbered from both edges, so a wall along the top surface can be inset 1 with other walls between it and the
// outer wall. Wall order follows these numbers: Inner/Outer and Outer/Inner order touching walls by inset,
// Inner/Outer/Inner prints inset 2+ before the outer wall and inset 1 after it. Walls chained from the outer walls
// (inset 1 touching one, inset k touching inset k - 1) keep their inset; any other wall takes one more than the deepest
// wall it touches, if any.
// outer_touch / inner_touch: the touching distance to an outer / an inner wall.
static void renumber_inner_walls_by_depth(const Arachne::VariableWidthLines &outer_walls, std::vector<Arachne::VariableWidthLines> &inner_walls,
                                          coord_t outer_touch, coord_t inner_touch)
{
    std::vector<Arachne::ExtrusionLine> lines;
    for (Arachne::VariableWidthLines &group : inner_walls)
        for (Arachne::ExtrusionLine &el : group)
            if (!el.empty())
                lines.emplace_back(std::move(el));
    if (lines.empty())
        return;

    // Lines whose bounding boxes, grown by the widest bead, do not overlap cannot touch.
    auto grown_bbox = [](const Arachne::ExtrusionLine &el) {
        BoundingBox bbox;
        coord_t     widest = 0;
        for (const Arachne::ExtrusionJunction &j : el.junctions) {
            bbox.merge(j.p);
            widest = std::max(widest, j.w);
        }
        return bbox.inflated(widest);
    };
    std::vector<BoundingBox> line_bboxes;
    line_bboxes.reserve(lines.size());
    for (const Arachne::ExtrusionLine &el : lines)
        line_bboxes.emplace_back(grown_bbox(el));
    // Integer coordinates put walls generated exactly the touching distance apart up to a few nanometres further.
    const double rounding        = double(scaled<coord_t>(0.001));
    const double outer_threshold = double(outer_touch) + rounding;
    const double inner_threshold = double(inner_touch) + rounding;
    auto touch = [&lines, &line_bboxes, inner_threshold](size_t a, size_t b) {
        return line_bboxes[a].overlap(line_bboxes[b]) && arachne_lines_touch(lines[a], lines[b], inner_threshold);
    };

    // Walls numbered from the outer walls.
    std::vector<size_t> depth(lines.size(), 0);
    std::vector<size_t> frontier;
    for (const Arachne::ExtrusionLine &outer : outer_walls) {
        const BoundingBox outer_bbox = grown_bbox(outer);
        for (size_t i = 0; i < lines.size(); ++i)
            if (depth[i] == 0 && lines[i].inset_idx == 1 && outer_bbox.overlap(line_bboxes[i]) && arachne_lines_touch(outer, lines[i], outer_threshold)) {
                depth[i] = 1;
                frontier.push_back(i);
            }
    }
    std::vector<size_t> numbered = frontier;
    for (size_t level = 1; !frontier.empty(); ++level) {
        std::vector<size_t> next;
        for (size_t i = 0; i < lines.size(); ++i)
            if (depth[i] == 0 && lines[i].inset_idx == level + 1)
                for (size_t f : frontier)
                    if (touch(f, i)) {
                        depth[i] = level + 1;
                        next.push_back(i);
                        break;
                    }
        numbered.insert(numbered.end(), next.begin(), next.end());
        frontier = std::move(next);
    }

    // The other walls, working away from those.
    frontier = std::move(numbered);
    while (!frontier.empty()) {
        std::vector<size_t> next;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (depth[i] != 0)
                continue;
            size_t deepest = 0;
            for (size_t f : frontier)
                if (depth[f] > deepest && touch(f, i))
                    deepest = depth[f];
            if (deepest > 0) {
                depth[i] = deepest + 1;
                next.push_back(i);
            }
        }
        frontier = std::move(next);
    }

    // Group g holds the walls of inset g + 1, as the caller expects.
    inner_walls.clear();
    for (size_t i = 0; i < lines.size(); ++i) {
        if (depth[i] > 0)
            lines[i].inset_idx = depth[i];
        if (inner_walls.size() < lines[i].inset_idx)
            inner_walls.resize(lines[i].inset_idx);
        inner_walls[lines[i].inset_idx - 1].emplace_back(std::move(lines[i]));
    }
}

/**
 * @brief Finds all perimeters touching a given set of reference lines, given as indexes.
 *
 * @param entities The list of PerimeterGeneratorArachneExtrusion entities.
 * @param referenceIndices A set of indices representing the reference points.
 * @param threshold_external The minimum touching distance for a reference perimeter with inset index 0
 * @param threshold_internal The minimum touching distance for a reference perimeter with inset index 1+
 * @param considered_inset_idx What perimeter inset index are we searching for (eg. if we are searching for first internal perimeters proximate to the current reference perimeter, this value should be set to 1 etc).
 * @return std::vector<int> A vector of indices representing the touching perimeters.
 */
std::vector<int> findAllTouchingPerimeters(const std::vector<PerimeterGeneratorArachneExtrusion>& entities, const std::unordered_set<int>& referenceIndices, size_t threshold_external, size_t threshold_internal , size_t considered_inset_idx) {
    std::unordered_set<int> touchingIndices;

    for (const int refIdx : referenceIndices) {
        const auto& referenceEntity = entities[refIdx];
        for (size_t i = 0; i < entities.size(); ++i) {
            // Skip already considered references and the reference entity
            if (referenceIndices.count(i) > 0) continue;
            const auto& entity = entities[i];
            if (entity.extrusion->inset_idx == 0) continue; // Ignore inset index 0 (external) perimeters from the re-ordering even if they are touching

            if (entity.extrusion->inset_idx != considered_inset_idx) { // Find Inset index perimeters that match the requested inset index
                continue; // skip if they dont match
            }

            // Add to touchingIndices if the lines touch.
            const double threshold = double(referenceEntity.extrusion->inset_idx == 0 ? threshold_external : threshold_internal);
            if (arachne_lines_touch(*referenceEntity.extrusion, *entity.extrusion, threshold)) {
                touchingIndices.insert(i);
            }
        }
    }
    return std::vector<int>(touchingIndices.begin(), touchingIndices.end());
}

/**
 * @brief Reorders perimeters based on proximity to the reference perimeter
 *
 * This approach finds all perimeters touching the external perimeter first and then finds all perimeters touching these new ones until none are left
 * It ensures a level-by-level traversal, similar to BFS in graph theory.
 *
 * @param entities The list of PerimeterGeneratorArachneExtrusion entities.
 * @param referenceIndex The index of the reference perimeter.
 * @param threshold_external The distance threshold to consider for proximity for a reference perimeter with inset index 0
 * @param threshold_internal The distance threshold to consider for proximity for a reference perimeter with inset index 1+
 * @return std::vector<PerimeterGeneratorArachneExtrusion> The reordered list of perimeters based on proximity.
 */
std::vector<PerimeterGeneratorArachneExtrusion> reorderPerimetersByProximity(std::vector<PerimeterGeneratorArachneExtrusion> entities, size_t threshold_external, size_t threshold_internal) {
    std::vector<PerimeterGeneratorArachneExtrusion> reordered;
    std::unordered_set<int> includedIndices;

    // Function to reorder perimeters starting from a given reference index
    auto reorderFromReference = [&](int referenceIndex) {
        // Find first level touching perimeters. A first level line touching another outer wall is shared by both: the
        // odd centre line of a wall too narrow for two inner walls, or an inner wall that turns where a narrow wall
        // pinches and runs back along the other outer wall. Those outer walls join this island and are printed before
        // it too, holes first.
        std::vector<int> outerIndices{referenceIndex};
        std::vector<int> firstLevelTouchingIndices;
        for (size_t next = 0; next < outerIndices.size(); ++next)
            for (int idx : findAllTouchingPerimeters(entities, {outerIndices[next]}, threshold_external, threshold_internal, 1)) {
                if (std::find(firstLevelTouchingIndices.begin(), firstLevelTouchingIndices.end(), idx) != firstLevelTouchingIndices.end())
                    continue;
                firstLevelTouchingIndices.push_back(idx);
                for (size_t i = 0; i < entities.size(); ++i)
                    if (entities[i].extrusion->inset_idx == 0 && includedIndices.count(int(i)) == 0 &&
                        std::find(outerIndices.begin(), outerIndices.end(), int(i)) == outerIndices.end() &&
                        arachne_lines_touch(*entities[i].extrusion, *entities[idx].extrusion, double(threshold_external)))
                        outerIndices.push_back(int(i));
            }
        std::stable_partition(outerIndices.begin(), outerIndices.end(),
                              [&entities](int idx) { return entities[idx].extrusion->is_closed && !entities[idx].is_contour; });
        // Bring the largest first level perimeter to the front
        // The longest first neighbour is most likely the dominant proximate perimeter
        // hence printing it immediately after the external perimeter should speed things up
        if (!firstLevelTouchingIndices.empty()) {
            auto maxIt = std::max_element(firstLevelTouchingIndices.begin(), firstLevelTouchingIndices.end(), [&entities](int a, int b) {
                return entities[a].extrusion->getLength() < entities[b].extrusion->getLength();
            });
            std::iter_swap(maxIt, firstLevelTouchingIndices.end() - 1);
        }
        // Insert first level perimeters into reordered list
        for (int idx : outerIndices) {
            reordered.push_back(entities[idx]);
            includedIndices.insert(idx);
        }

        for (int idx : firstLevelTouchingIndices) {
            if (includedIndices.count(idx) == 0) {
                reordered.push_back(entities[idx]);
                includedIndices.insert(idx);
            }
        }

        // Loop through all inset indices above 1
        size_t currentInsetIndex = 2;
        while (true) {
            std::unordered_set<int> currentLevelIndices(firstLevelTouchingIndices.begin(), firstLevelTouchingIndices.end());
            std::vector<int> currentLevelTouchingIndices = findAllTouchingPerimeters(entities, currentLevelIndices, threshold_external, threshold_internal, currentInsetIndex);

            // Break if no more touching perimeters are found
            if (currentLevelTouchingIndices.empty()) {
                break;
            }

            // Exclude any already included indices from the current level touching indices
            currentLevelTouchingIndices.erase(
                std::remove_if(currentLevelTouchingIndices.begin(), currentLevelTouchingIndices.end(),
                    [&](int idx) { return includedIndices.count(idx) > 0; }),
                currentLevelTouchingIndices.end());

            // Bring the largest current level perimeter to the end
            if (!currentLevelTouchingIndices.empty()) {
                auto maxIt = std::max_element(currentLevelTouchingIndices.begin(), currentLevelTouchingIndices.end(), [&entities](int a, int b) {
                    return entities[a].extrusion->getLength() < entities[b].extrusion->getLength();
                });
                std::iter_swap(maxIt, currentLevelTouchingIndices.begin());
            }

            // Insert current level perimeters into reordered list
            for (int idx : currentLevelTouchingIndices) {
                if (includedIndices.count(idx) == 0) {
                    reordered.push_back(entities[idx]);
                    includedIndices.insert(idx);
                }
            }

            // Prepare for the next level
            firstLevelTouchingIndices = currentLevelTouchingIndices;
            currentInsetIndex++;
        }
    };

    // Loop through all perimeters and reorder starting from each inset index 0 perimeter
    for (size_t refIdx = 0; refIdx < entities.size(); ++refIdx) {
        if (entities[refIdx].extrusion->inset_idx == 0 && includedIndices.count(refIdx) == 0) {
            reorderFromReference(refIdx);
        }
    }

    // Append any remaining entities that were not included
    for (size_t i = 0; i < entities.size(); ++i) {
        if (includedIndices.count(i) == 0) {
            reordered.push_back(entities[i]);
        }
    }

    return reordered;
}

/**
 * @brief Reorders the vector to bring external perimeter (i.e. paths with inset index 0) that are also contours (i.e. external facing lines) to the front.
 *
 * This function uses a stable partition to move all external perimeter contour elements to the front of the vector,
 * while maintaining the relative order of non-contour elements.
 *
 * @param ordered_extrusions The vector of PerimeterGeneratorArachneExtrusion to reorder.
 */
void bringContoursToFront(std::vector<PerimeterGeneratorArachneExtrusion>& ordered_extrusions) {
    std::stable_partition(ordered_extrusions.begin(), ordered_extrusions.end(), [](const PerimeterGeneratorArachneExtrusion& extrusion) {
        return (extrusion.extrusion->is_contour() && extrusion.extrusion->inset_idx==0);
    });
}
// ORCA:
// Inner Outer Inner wall ordering mode perimeter order optimisation functions ended


// Thanks, Cura developers, for implementing an algorithm for generating perimeters with variable width (Arachne) that is based on the paper
// "A framework for adaptive width control of dense contour-parallel toolpaths in fused deposition modeling"
void PerimeterGenerator::process_arachne()
{
    group_region_by_fuzzify(*this);

    // other perimeters
    m_mm3_per_mm = this->perimeter_flow.mm3_per_mm();
    coord_t perimeter_spacing = this->perimeter_flow.scaled_spacing();

    // external perimeters
    m_ext_mm3_per_mm = this->ext_perimeter_flow.mm3_per_mm();
    coord_t ext_perimeter_width = this->ext_perimeter_flow.scaled_width();
    coord_t ext_perimeter_spacing = this->ext_perimeter_flow.scaled_spacing();
    coord_t ext_perimeter_spacing2 = scaled<coord_t>(0.5f * (this->ext_perimeter_flow.spacing() + this->perimeter_flow.spacing()));
    // overhang perimeters
    m_mm3_per_mm_overhang = this->overhang_flow.mm3_per_mm();

    // solid infill
    coord_t solid_infill_spacing = this->solid_infill_flow.scaled_spacing();

    // prepare grown lower layer slices for overhang detection
    if (this->lower_slices != nullptr && this->config->detect_overhang_wall) {
        // We consider overhang any part where the entire nozzle diameter is not supported by the
        // lower layer, so we take lower slices and offset them by half the nozzle diameter used
        // in the current layer
        double nozzle_diameter = nozzle_diameter_for_filament(*this->print_config, unsigned(this->config->wall_filament.value));
        m_lower_slices_polygons = offset(*this->lower_slices, float(scale_(+nozzle_diameter / 2)));
    }

    Surfaces all_surfaces = this->slices->surfaces;

    process_no_bridge(all_surfaces, perimeter_spacing, ext_perimeter_width);
    // BBS: don't simplify too much which influence arc fitting when export gcode if arc_fitting is enabled
    double surface_simplify_resolution = (print_config->enable_arc_fitting && !this->has_fuzzy_skin) ? 0.2 * m_scaled_resolution : m_scaled_resolution;
    // we need to process each island separately because we might have different
    // extra perimeters for each one
    // ORCA: no one-wall option has a surface to act on without the shell behind it, see
    // has_top_shell_layers() / has_bottom_shell_layers(). Gated here so every use below - including the
    // topmost and first layers - sees the same answer.
    const bool only_one_wall_top         = this->config->only_one_wall_top && has_top_shell_layers(*this->config);
    const bool only_one_wall_first_layer = this->config->only_one_wall_first_layer && has_bottom_shell_layers(*this->config);
    // The first layer is only_one_wall_first_layer's.
    const bool only_one_wall_bottom      = this->config->only_one_wall_bottom && has_bottom_shell_layers(*this->config) && this->lower_slices != nullptr;

    // EdgeSlicer, thin feature notice: what Arachne can not follow on this layer, in the model's own widths (observation
    // only). A feature of model width w reaches Arachne as w less the shrink below, so it gets no line under
    // input_width + shrink, and the line printed for the thinnest ones is output_width + the line's own overhang.
    ThinFeatureLimits thin_limits;
    const bool        observe_thin = this->thin_features != nullptr && this->config->wall_loops > 0;
    if (observe_thin) {
        const bool   precise = config->precise_outer_wall && config->wall_sequence == WallSequence::InnerOuter;
        const double shrink  = precise ? double(ext_perimeter_width - ext_perimeter_spacing) : 0.5 * double(ext_perimeter_width - ext_perimeter_spacing);
        const Arachne::WideningLimits widening = Arachne::widening_limits(
            Arachne::make_paths_params(this->layer_id, *object_config, *print_config, this->config), ext_perimeter_spacing, perimeter_spacing, layer_height);
        thin_limits.skip_width = widening.input_width + coord_t(std::lround(2. * shrink));
        thin_limits.line_width = scaled<coord_t>(Flow::rounded_rectangle_extrusion_width_from_spacing(unscale<float>(widening.output_width), float(layer_height)));
        thin_limits.min_length = 2 * ext_perimeter_width;
    }
    for (const Surface& surface : all_surfaces) {
        if (observe_thin)
            this->observe_thin_features(ExPolygons{ surface.expolygon }, thin_limits, 1, ext_perimeter_spacing, perimeter_spacing);
        coord_t bead_width_0 = ext_perimeter_spacing;
        // detect how many perimeters must be generated for this island
        int loop_number = this->config->wall_loops + surface.extra_perimeters - 1; // 0-indexed loops
        int sparse_infill_density = this->config->sparse_infill_density.value;
        if (this->config->alternate_extra_wall && this->layer_id % 2 == 1 && !m_spiral_vase && sparse_infill_density > 0) // add alternating extra wall
            loop_number++;

        // Set the bottommost layer to be one wall
        const bool is_bottom_layer = (this->layer_id == object_config->raft_layers) ? true : false;
        if (is_bottom_layer && only_one_wall_first_layer)
            loop_number = 0;

        // Orca: set the topmost layer to be one wall according to the config
        const bool is_topmost_layer = (this->upper_slices == nullptr) ? true : false;
        const bool open_top = only_one_wall_top && this->has_open_top(surface.expolygon);
        if (is_topmost_layer && loop_number > 0 && only_one_wall_top && ! open_top)
            loop_number = 0;
        
        auto apply_precise_outer_wall = config->precise_outer_wall && config->wall_sequence == WallSequence::InnerOuter;
        // Orca: properly adjust offset for the outer wall if precise_outer_wall is enabled.
        ExPolygons last = offset_ex(surface.expolygon.simplify_p(surface_simplify_resolution),
                       apply_precise_outer_wall? -float(ext_perimeter_width - ext_perimeter_spacing )
                                                 : -float(ext_perimeter_width / 2. - ext_perimeter_spacing / 2.));
        
        // EdgeSlicer, Fine detail: the region config carries the level, so a modifier can set it.
        Arachne::WallToolPathsParams input_params = Arachne::make_paths_params(this->layer_id, *object_config, *print_config, this->config);
        // Set params is_top_or_bottom_layer for adjusting short-wall removal sensitivity.
        input_params.is_top_or_bottom_layer = (is_bottom_layer || is_topmost_layer) ? true : false;

        coord_t wall_0_inset = 0;
        if (apply_precise_outer_wall)
           wall_0_inset = -coord_t(ext_perimeter_width / 2 - ext_perimeter_spacing / 2);

        //PS: One wall top surface for Arachne
        ExPolygons top_expolygons;
        // ORCA: only_one_wall_bottom, the bottom surface counterpart.
        ExPolygons bottom_expolygons;

        const coord_t perimeter_width = this->perimeter_flow.scaled_width();

        // Filter out areas that are too thin and expand top surface polygons a bit to hide the wall line.
        // ORCA: skip if the top surface area is smaller than "min_width_top_surface"
        const float top_surface_min_width = std::max<float>(float(ext_perimeter_spacing) / 4.f + scaled<float>(0.00001), float(scale_(config->min_width_top_surface.get_abs_value(unscale_(perimeter_width)))) / 4.f);

        // ORCA: filtered as the top ones below, but bridges count, and grown by half a wall: the cut below then takes the
        // wall straddling the edge, which would keep the fill off the support, and not the one behind it.
        auto get_bottom_expolygons = [&](const ExPolygons &contour) {
            const BoundingBox contour_bbox = get_extents(contour).inflated(SCALED_EPSILON);
            ExPolygons bottom = diff_ex(contour, ClipperUtils::clip_clipper_polygons_with_subject_bbox(*lower_slices, contour_bbox));
            if (bottom.empty())
                return bottom;
            bottom = offset2_ex(bottom, -top_surface_min_width, top_surface_min_width + float(perimeter_width) / 2.f);
            return intersection_ex(bottom, contour);
        };
        // ORCA: islands without a bottom surface skip the second wall pass.
        const bool one_wall_top    = only_one_wall_top && (upper_slices != nullptr || open_top);
        const bool one_wall_bottom = only_one_wall_bottom && loop_number > 0 && ! get_bottom_expolygons(last).empty();

        // Calculate how many inner loops remain when TopSurfaces is selected.
        const int inner_loop_number = (one_wall_top || one_wall_bottom) ? loop_number - 1 : -1;

        // Set one perimeter when TopSurfaces is selected.
        if ((only_one_wall_top || one_wall_bottom) && loop_number > 0)
            loop_number = 0;

        Arachne::WallToolPathsParams input_params_tmp = input_params;
        // These walls are all the island prints, so keep their last line however short. The inner walls generated
        // below use input_params: they sit inside an outer wall that is already printed.
        input_params_tmp.keep_last_printed_line = true;

        Polygons   last_p = to_polygons(last);
        Arachne::WallToolPaths wallToolPaths(last_p, bead_width_0, perimeter_spacing, coord_t(loop_number + 1),
                                               wall_0_inset, layer_height, input_params_tmp);
        std::vector<Arachne::VariableWidthLines>   perimeters = wallToolPaths.getToolPaths();
        ExPolygons  infill_contour = union_ex(wallToolPaths.getInnerContour());

        // Check if there are some remaining perimeters to generate (the number of perimeters
        // is greater than one together with enabled the single perimeter on top surface feature).
        if (inner_loop_number >= 0) {
            // Get top ExPolygons from the given contour. uncovered reports whether the upper layer leaves any of the
            // contour uncovered, before bridges and too thin areas are filtered out.
            auto get_top_expolygons = [&](const ExPolygons &contour, bool &uncovered) {
                uncovered = false;
                if (! one_wall_top)
                    return ExPolygons();
                BoundingBox contour_bbox = get_extents(contour);
                contour_bbox.offset(SCALED_EPSILON);

                Polygons upper_slices_clipped;
                if (object_config->interface_shells || (has_bounded_paint_depth && object_config->paint_depth_solid_interfaces)) {
                    if (this->upper_slices_same_region != nullptr) {
                        auto upper_slicer_same_region = to_expolygons(this->upper_slices_same_region->surfaces);
                        upper_slices_clipped = ClipperUtils::clip_clipper_polygons_with_subject_bbox(upper_slicer_same_region, contour_bbox);
                    }
                } else if (upper_slices != nullptr)
                    upper_slices_clipped = ClipperUtils::clip_clipper_polygons_with_subject_bbox(*upper_slices, contour_bbox);

                ExPolygons top = diff_ex(contour, upper_slices_clipped);
                if (open_top && !top.empty())
                    top = diff_ex(top, ClipperUtils::clip_clipper_polygons_with_subject_bbox(*this->open_tops, contour_bbox));
                uncovered      = !top.empty();
                if (top.empty())
                    return top;

                if (lower_slices != nullptr) {
                    const float      bridge_offset          = float(std::max<coord_t>(ext_perimeter_spacing, perimeter_width));
                    const Polygons   lower_slices_clipped   = ClipperUtils::clip_clipper_polygons_with_subject_bbox(*lower_slices, contour_bbox);
                    const ExPolygons current_slices_bridges = offset_ex(diff_ex(top, lower_slices_clipped), bridge_offset);

                    // Remove bridges from top surface polygons.
                    top = diff_ex(top, current_slices_bridges);
                }

                // Shrink the polygon to remove the small areas, then expand it back out plus a maragin to hide the wall line a little.
                // ORCA: Expand the polygon with half the perimeter width in addition to the contracted amount,
                // not the full perimeter width as PS does, to enable thin lettering to print on the top surface without nozzle collisions
                // due to thin lines being generated
                top = offset2_ex(top, -top_surface_min_width, top_surface_min_width + float(perimeter_width * 0.85));

                return intersection_ex(top, contour);
            };

            // Walls with the full count, as generated when the single perimeter feature is disabled. Generated on first use.
            std::vector<Arachne::VariableWidthLines> full_perimeters;
            Polygons                                 full_inner_contour;
            bool                                     full_perimeters_generated = false;
            auto generate_full_perimeters = [&]() {
                if (full_perimeters_generated)
                    return;
                Arachne::WallToolPaths full_tool_paths(last_p, bead_width_0, perimeter_spacing, coord_t(inner_loop_number + 2), wall_0_inset, layer_height, input_params_tmp);
                full_perimeters           = full_tool_paths.getToolPaths();
                full_inner_contour        = full_tool_paths.getInnerContour();
                full_perimeters_generated = true;
            };

            // ORCA: the single wall pass allows Arachne 2 beads across a wall, so it fills a wall narrower than 3 outer wall
            // widths by widening both, where the full pass adds a middle bead. Over the top surface that is the intent;
            // anywhere else it leaves no room for the inner walls. When the single wall pass's outer walls run away from
            // the full pass's outside the top surface, take the full pass's outer walls and the area inside them instead.
            const coord_t outer_wall_tolerance = bead_width_0 / 10;
            if (widest_bead(perimeters) > bead_width_0 + 2 * outer_wall_tolerance) {
                // The single wall pass's inner contour where it widens no bead: inside nominal width outer walls.
                const ExPolygons nominal_infill_contour = offset_ex(last, -float(bead_width_0 + wall_0_inset));
                bool             nominal_uncovered      = false;
                ExPolygons       one_wall_surfaces      = get_top_expolygons(nominal_infill_contour, nominal_uncovered);
                if (one_wall_bottom) {
                    ExPolygons nominal_bottom = get_bottom_expolygons(nominal_infill_contour);
                    nominal_uncovered |= ! nominal_bottom.empty();
                    append(one_wall_surfaces, std::move(nominal_bottom));
                }
                // Grown by an outer wall width to take in the outer walls bordering the top or bottom surface.
                const ExPolygons top_zone = offset_ex(one_wall_surfaces, float(bead_width_0));
                if (nominal_uncovered) {
                    generate_full_perimeters();
                    if (! full_perimeters.empty() && ! full_perimeters.front().empty() &&
                        length_off_reference(perimeters, full_perimeters.front(), top_zone, outer_wall_tolerance) > double(perimeter_width)) {
                        perimeters     = { full_perimeters.front() };
                        infill_contour = diff_ex(nominal_infill_contour, walls_footprint(full_perimeters.front()), ApplySafetyOffset::Yes);
                    }
                }
            }

            bool uncovered = false;
            top_expolygons = get_top_expolygons(infill_contour, uncovered);
            if (one_wall_bottom)
                bottom_expolygons = get_bottom_expolygons(infill_contour);

            if (uncovered || ! bottom_expolygons.empty()) {
                // ORCA: onion the real region (inside the outer wall) so the remaining walls follow the actual
                // geometry, then cut away the parts over the top surface. Re-onioning the non-top complement
                // instead - the fallback when there is no top fill - walls the top/non-top interface and rings
                // top-surface islands with inner walls that don't exist when the feature is disabled. Bottom
                // surfaces always have a fill to take the walls' place.
                const bool     clip_walls_over_top = top_fill_replaces_inner_walls(*this->config);
                const bool     reroute_over_top    = uncovered && ! clip_walls_over_top;
                const Polygons inner_region        = to_polygons(offset_ex(reroute_over_top ? diff_ex(infill_contour, top_expolygons)
                                                                                            : infill_contour,
                                                                          wall_0_inset));
                Arachne::WallToolPaths inner_wall_tool_paths(inner_region, perimeter_spacing, perimeter_spacing, coord_t(inner_loop_number + 1), 0, layer_height, input_params);
                std::vector<Arachne::VariableWidthLines> inner_perimeters = inner_wall_tool_paths.getToolPaths();

                // A wall cut for a bottom surface can reach past it; the fill takes all it leaves.
                Polygons walls_before_bottom;
                if (! bottom_expolygons.empty())
                    for (const Arachne::VariableWidthLines &walls : inner_perimeters)
                        append(walls_before_bottom, walls_footprint(walls));
                if (clip_walls_over_top || ! bottom_expolygons.empty()) {
                    const ExPolygons cut_region = ! clip_walls_over_top     ? bottom_expolygons :
                                                  bottom_expolygons.empty() ? top_expolygons :
                                                                              union_ex(top_expolygons, bottom_expolygons);
                    Polygons kept_over_top;
                    clip_inner_walls_over_top(inner_perimeters, cut_region, perimeter_width, kept_over_top);
                    // Route the top and bottom fills around the walls kept despite grazing them.
                    if (! kept_over_top.empty()) {
                        top_expolygons    = diff_ex(top_expolygons, kept_over_top);
                        bottom_expolygons = diff_ex(bottom_expolygons, kept_over_top);
                    }
                }

                // Recalculate indexes of inner perimeters before merging them.
                if (!perimeters.empty()) {
                    for (Arachne::VariableWidthLines &inner_perimeter : inner_perimeters) {
                        if (inner_perimeter.empty())
                            continue;
                        for (Arachne::ExtrusionLine &el : inner_perimeter)
                            ++el.inset_idx;
                    }
                }
                // Orca #16894: the not-top region also starts walls at the top surface boundary, numbered from there.
                if (reroute_over_top && perimeters.size() == 1)
                    renumber_inner_walls_by_depth(perimeters.front(), inner_perimeters,
                                                  apply_precise_outer_wall ? ext_perimeter_spacing + perimeter_spacing / 2
                                                                           : (ext_perimeter_spacing + perimeter_spacing) / 2,
                                                  perimeter_spacing);

                perimeters.insert(perimeters.end(), inner_perimeters.begin(), inner_perimeters.end());
                infill_contour = union_ex(top_expolygons, inner_wall_tool_paths.getInnerContour());
                if (! bottom_expolygons.empty())
                    infill_contour = union_ex(infill_contour, bottom_expolygons);
                if (! walls_before_bottom.empty()) {
                    Polygons walls_after;
                    for (const Arachne::VariableWidthLines &walls : inner_perimeters)
                        append(walls_after, walls_footprint(walls));
                    infill_contour = union_ex(infill_contour, intersection_ex(diff_ex(walls_before_bottom, walls_after),
                                                                              offset(bottom_expolygons, float(perimeter_width))));
                }
            } else {
                // There is no top or bottom surface ExPolygon, so use the walls generated like when the single
                // perimeter feature is disabled.
                generate_full_perimeters();
                perimeters     = std::move(full_perimeters);
                infill_contour = union_ex(full_inner_contour);
            }
        }
        //PS

        loop_number = int(perimeters.size()) - 1;

        #ifdef ARACHNE_DEBUG
        {
            static int iRun = 0;
            export_perimeters_to_svg(debug_out_path("arachne-perimeters-%d-%d.svg", layer_id, iRun++), to_polygons(last), perimeters, union_ex(wallToolPaths.getInnerContour()));
        }
#endif

        // All closed ExtrusionLine should have the same the first and the last point.
        // But in rare cases, Arachne produce ExtrusionLine marked as closed but without
        // equal the first and the last point.
        assert([&perimeters = std::as_const(perimeters)]() -> bool {
            for (const Arachne::VariableWidthLines& perimeter : perimeters)
                for (const Arachne::ExtrusionLine& el : perimeter)
                    if (el.is_closed && el.junctions.front().p != el.junctions.back().p)
                        return false;
            return true;
        }());

        int start_perimeter = int(perimeters.size()) - 1;
        int end_perimeter = -1;
        int direction = -1;

		bool is_outer_wall_first =
            	this->config->wall_sequence == WallSequence::OuterInner ||
            	this->config->wall_sequence == WallSequence::InnerOuterInner;
        
        if (layer_id == 0){ // disable inner outer inner algorithm after the first layer
        	is_outer_wall_first =
            	this->config->wall_sequence == WallSequence::OuterInner || this->outer_walls_first_for_brim();
        }
        if (is_outer_wall_first) {
            start_perimeter = 0;
            end_perimeter = int(perimeters.size());
            direction = 1;
        }

        std::vector<Arachne::ExtrusionLine*> all_extrusions;
        for (int perimeter_idx = start_perimeter; perimeter_idx != end_perimeter; perimeter_idx += direction) {
            if (perimeters[perimeter_idx].empty())
                continue;
            for (Arachne::ExtrusionLine& wall : perimeters[perimeter_idx])
                all_extrusions.emplace_back(&wall);
        }

        // Find topological order with constraints from extrusions_constrains.
        std::vector<size_t>              blocked(all_extrusions.size(), 0); // Value indicating how many extrusions it is blocking (preceding extrusions) an extrusion.
        std::vector<std::vector<size_t>> blocking(all_extrusions.size());   // Each extrusion contains a vector of extrusions that are blocked by this extrusion.
        std::unordered_map<const Arachne::ExtrusionLine*, size_t> map_extrusion_to_idx;
        for (size_t idx = 0; idx < all_extrusions.size(); idx++)
            map_extrusion_to_idx.emplace(all_extrusions[idx], idx);

        auto extrusions_constrains = Arachne::WallToolPaths::getRegionOrder(all_extrusions, is_outer_wall_first);
        for (auto [before, after] : extrusions_constrains) {
            auto after_it = map_extrusion_to_idx.find(after);
            ++blocked[after_it->second];
            blocking[map_extrusion_to_idx.find(before)->second].emplace_back(after_it->second);
        }

        std::vector<bool> processed(all_extrusions.size(), false);          // Indicate that the extrusion was already processed.
        Point             current_position = all_extrusions.empty() ? Point::Zero() : all_extrusions.front()->junctions.front().p; // Some starting position.
        std::vector<PerimeterGeneratorArachneExtrusion> ordered_extrusions;         // To store our result in. At the end we'll std::swap.
        ordered_extrusions.reserve(all_extrusions.size());

        while (ordered_extrusions.size() < all_extrusions.size()) {
            size_t best_candidate = 0;
            double best_distance_sqr = std::numeric_limits<double>::max();
            bool   is_best_closed = false;

            std::vector<size_t> available_candidates;
            for (size_t candidate = 0; candidate < all_extrusions.size(); ++candidate) {
                if (processed[candidate] || blocked[candidate])
                    continue; // Not a valid candidate.
                available_candidates.push_back(candidate);
            }

            std::sort(available_candidates.begin(), available_candidates.end(), [&all_extrusions](const size_t a_idx, const size_t b_idx) -> bool {
                return all_extrusions[a_idx]->is_closed < all_extrusions[b_idx]->is_closed;
                });

            for (const size_t candidate_path_idx : available_candidates) {
                auto& path = all_extrusions[candidate_path_idx];

                if (path->junctions.empty()) { // No vertices in the path. Can't find the start position then or really plan it in. Put that at the end.
                    if (best_distance_sqr == std::numeric_limits<double>::max()) {
                        best_candidate = candidate_path_idx;
                        is_best_closed = path->is_closed;
                    }
                    continue;
                }

                const Point candidate_position = path->junctions.front().p;
                double      distance_sqr = (current_position - candidate_position).cast<double>().norm();
                if (distance_sqr < best_distance_sqr) { // Closer than the best candidate so far.
                    if (path->is_closed || (!path->is_closed && best_distance_sqr != std::numeric_limits<double>::max()) || (!path->is_closed && !is_best_closed)) {
                        best_candidate = candidate_path_idx;
                        best_distance_sqr = distance_sqr;
                        is_best_closed = path->is_closed;
                    }
                }
            }

            auto& best_path = all_extrusions[best_candidate];
            ordered_extrusions.push_back({ best_path, best_path->is_contour() });
            processed[best_candidate] = true;
            for (size_t unlocked_idx : blocking[best_candidate])
                blocked[unlocked_idx]--;

            if (!best_path->junctions.empty()) { //If all paths were empty, the best path is still empty. We don't upate the current position then.
                if (best_path->is_closed)
                    current_position = best_path->junctions[0].p; //We end where we started.
                else
                    current_position = best_path->junctions.back().p; //Pick the other end from where we started.
            }
        }

        // Ultra: offset layers - raised (odd) walls must print after the flat ones.
        if (this->config->offset_layers) {
            std::sort(ordered_extrusions.begin(), ordered_extrusions.end(),
                [](const PerimeterGeneratorArachneExtrusion& a, const PerimeterGeneratorArachneExtrusion& b) -> bool {
                    return a.extrusion->inset_idx % 2 < b.extrusion->inset_idx % 2; // strict: <= is not a strict weak ordering and std::sort on it is UB
                });
        }

       // printf("New Layer: Layer ID %d\n",layer_id); //debug - new layer
        if (this->config->wall_sequence == WallSequence::InnerOuterInner && layer_id > 0 && !this->config->offset_layers) { // only enable inner outer inner algorithm after first layer
            if (ordered_extrusions.size() > 2) { // 3 walls minimum needed to do inner outer inner ordering
                int position = 0; // index to run the re-ordering for multiple external perimeters in a single island.
                int arr_i, arr_j = 0;    // indexes to run through the walls in the for loops
                int outer, first_internal, second_internal, max_internal, current_perimeter; // allocate index values
                
                // To address any remaining scenarios where the outer perimeter contour is not first on the list as arachne sometimes reorders the perimeters when clustering
                // for OI mode that is used the basis for IOI
                bringContoursToFront(ordered_extrusions);
                std::vector<PerimeterGeneratorArachneExtrusion> reordered_extrusions;
                
                // Debug statement to print spacing values:
                //printf("External threshold - Ext perimeter: %d Ext spacing: %d Int perimeter: %d Int spacing: %d\n", this->ext_perimeter_flow.scaled_width(),this->ext_perimeter_flow.scaled_spacing(),this->perimeter_flow.scaled_width(), this->perimeter_flow.scaled_spacing());

                // Get searching thresholds. For an external perimeter we take the external perimeter spacing/2 plus the internal perimeter spacing/2 and expand by the factor
                // rounding errors. When precise wall is enabled, the external perimeter full spacing is used.
                coord_t threshold_external = (apply_precise_outer_wall)
                    // Precise outer wall ⇒ use “full external spacing”
                    ? ( this->ext_perimeter_flow.scaled_spacing()
                        + this->perimeter_flow.scaled_spacing()/2.0 )
                    // Normal ⇒ half ext spacing + half int spacing
                    : ( this->ext_perimeter_flow.scaled_spacing()/2.0
                        + this->perimeter_flow.scaled_spacing()/2.0 );
                
                // For the intenal perimeter threshold, the distance is the internal perimeter spacing expanded by the factor to cover rounding errors.
                coord_t threshold_internal = this->perimeter_flow.scaled_spacing();
                
                // Re-order extrusions based on distance
                // Alorithm will aggresively optimise for the appearance of the outermost perimeter
                ordered_extrusions = reorderPerimetersByProximity(ordered_extrusions,threshold_external,threshold_internal );
                reordered_extrusions = ordered_extrusions; // copy them into the reordered extrusions vector to allow for IOI operations to be performed below without altering the base ordered extrusions list.
                
                // Now start the sandwich mode wall re-ordering using the reordered_extrusions as the basis
                // scan to find the external perimeter, first internal, second internal and last perimeter in the island.
                // We then advance the position index to move to the second island and continue until there are no more
                // perimeters left.
                while (position < reordered_extrusions.size()) {
                    outer = first_internal = second_internal = current_perimeter = -1; // initialise all index values to -1
                    max_internal = reordered_extrusions.size()-1; // initialise the maximum internal perimeter to the last perimeter on the extrusion list
                    // run through the walls to get the index values that need re-ordering until the first one for each
                    // is found. Start at "position" index to enable the for loop to iterate for multiple external
                    // perimeters in a single island
                    // printf("Reorder Loop. Position %d, extrusion list size: %d, Outer index %d, inner index %d, second inner index %d\n", position, reordered_extrusions.size(),outer,first_internal,second_internal);
                    for (arr_i = position; arr_i < reordered_extrusions.size(); ++arr_i) {
                        // printf("Perimeter: extrusion inset index %d, ordered extrusions array position %d\n",reordered_extrusions[arr_i].extrusion->inset_idx, arr_i);
                        switch (reordered_extrusions[arr_i].extrusion->inset_idx) {
                            case 0: // external perimeter
                                if (outer == -1)
                                    outer = arr_i;
                                break;
                            case 1: // first internal wall
                                if (first_internal==-1 && arr_i>outer && outer!=-1){
                                    first_internal = arr_i;
                                }
                                break;
                            case 2: // second internal wall
                                if (second_internal == -1 && arr_i > first_internal && outer!=-1){
                                    second_internal = arr_i;
                                }
                                break;
                        }
                        if(outer >-1 && first_internal>-1 && reordered_extrusions[arr_i].extrusion->inset_idx == 0){  // found a new external perimeter after we've found at least a first internal perimeter to re-order.
                                                                                                                      // This means we entered a new island.
                            arr_i=arr_i-1; //step back one perimeter
                            max_internal = arr_i; // new maximum internal perimeter is now this as we have found a new external perimeter, hence a new island.
                            break; // exit the for loop
                        }
                    }
                    
                    // printf("Layer ID %d, Outer index %d, inner index %d, second inner index %d, maximum internal perimeter %d \n",layer_id,outer,first_internal,second_internal, max_internal);
                    if (outer > -1 && first_internal > -1 && second_internal > -1) { // found all three perimeters to re-order? If not the perimeters will be processed outside in.
                        std::vector<PerimeterGeneratorArachneExtrusion> inner_outer_extrusions; // temporary array to hold extrusions for reordering
                        inner_outer_extrusions.resize(max_internal - position + 1); // reserve array containing the number of perimeters before a new island. Variables are array indexes hence need to add +1 to convert to position allocations
                        // printf("Allocated array size %d, max_internal index %d, start position index %d \n",max_internal-position+1,max_internal,position);
                        
                        for (arr_j = max_internal; arr_j >=position; --arr_j){ // go inside out towards the external perimeter (perimeters in reverse order) and store all internal perimeters until the first one identified with inset index 2
                            if(arr_j >= second_internal){
                                //printf("Inside out loop: Mapped perimeter index %d to array position %d\n", arr_j, max_internal-arr_j);
                                inner_outer_extrusions[max_internal-arr_j] = reordered_extrusions[arr_j];
                                current_perimeter++; 
                            }
                        }
                        
                        for (arr_j = position; arr_j < second_internal; ++arr_j){ // go outside in and map the remaining perimeters (external and first internal wall(s)) using the outside in wall order
                            // printf("Outside in loop: Mapped perimeter index %d to array position %d\n", arr_j, current_perimeter+1);
                            inner_outer_extrusions[++current_perimeter] = reordered_extrusions[arr_j];
                        }
                        
                        for(arr_j = position; arr_j <= max_internal; ++arr_j) // replace perimeter array with the new re-ordered array
                            ordered_extrusions[arr_j] = inner_outer_extrusions[arr_j-position];
                    }
                    // go to the next perimeter from the current position to continue scanning for external walls in the same island
                    position = arr_i + 1;
                }
            }
        }
        
        bool steep_overhang_contour = false;
        bool steep_overhang_hole    = false;
        const WallDirection wall_direction = config->wall_direction;
        if (wall_direction != WallDirection::Auto) {
            // Skip steep overhang detection if wall direction is specified
            steep_overhang_contour = true;
            steep_overhang_hole    = true;
        }
        if (ExtrusionEntityCollection extrusion_coll = traverse_extrusions(*this, ordered_extrusions, steep_overhang_contour, steep_overhang_hole); !extrusion_coll.empty()) {
            // All walls are counter-clockwise initially, so we don't need to reorient it if that's what we want
            if (wall_direction != WallDirection::CounterClockwise) {
                reorient_perimeters(extrusion_coll, steep_overhang_contour, steep_overhang_hole,
                                    // Reverse internal only if the wall direction is auto
                                    this->config->overhang_reverse_internal_only && wall_direction == WallDirection::Auto);
            }
            defer_unsupported_loops(*this, extrusion_coll);
            if (surface.counter_circle_compensation || !surface.holes_circle_compensation.empty())
                flag_arachne_circle_compensation(extrusion_coll, surface, last.size() == 1);
            this->loops->append(extrusion_coll);
        }

        const coord_t spacing = (perimeters.size() == 1) ? ext_perimeter_spacing2 : perimeter_spacing;

        if (offset_ex(infill_contour, -float(spacing / 2.)).empty())
            infill_contour.clear(); // Infill region is too small, so let's filter it out.

        // create one more offset to be used as boundary for fill
        // we offset by half the perimeter spacing (to get to the actual infill boundary)
        // and then we offset back and forth by half the infill spacing to only consider the
        // non-collapsing regions
        coord_t inset =
            (loop_number < 0) ? 0 :
            (loop_number == 0) ?
            // one loop
            ext_perimeter_spacing :
            // two or more loops?
            perimeter_spacing;
        coord_t top_inset = inset;
        
        top_inset = coord_t(scale_(this->config->top_bottom_infill_wall_overlap.get_abs_value(unscale<double>(inset))));
        if(is_topmost_layer || is_bottom_layer)
            inset = coord_t(scale_(this->config->top_bottom_infill_wall_overlap.get_abs_value(unscale<double>(inset))));
        else
            inset = coord_t(scale_(this->config->infill_wall_overlap.get_abs_value(unscale<double>(inset))));
        
        // simplify infill contours according to resolution
        Polygons pp;
        for (ExPolygon& ex : infill_contour)
            ex.simplify_p(m_scaled_resolution, &pp);
        ExPolygons not_filled_exp = union_ex(pp);
        // collapse too narrow infill areas
        const auto    min_perimeter_infill_spacing = coord_t(solid_infill_spacing * (1. - INSET_OVERLAP_TOLERANCE));

        ExPolygons infill_exp = offset2_ex(
            not_filled_exp,
            float(-min_perimeter_infill_spacing / 2.),
            float(inset + min_perimeter_infill_spacing / 2.));
        // append infill areas to fill_surfaces
        if (!top_expolygons.empty()) {
            infill_exp = union_ex(infill_exp, offset_ex(top_expolygons, double(top_inset)));
        }
        if (!bottom_expolygons.empty())
            infill_exp = union_ex(infill_exp, offset_ex(bottom_expolygons, double(top_inset)));
        this->fill_surfaces->append(infill_exp, stInternal);

        apply_extra_perimeters(infill_exp, surface.expolygon);

        // BBS: get the no-overlap infill expolygons
        {
            ExPolygons polyWithoutOverlap;
            polyWithoutOverlap = offset2_ex(
                not_filled_exp,
                float(-min_perimeter_infill_spacing / 2.),
                float(+min_perimeter_infill_spacing / 2.));
            if (!top_expolygons.empty())
                polyWithoutOverlap = union_ex(polyWithoutOverlap, top_expolygons);
            if (!bottom_expolygons.empty())
                polyWithoutOverlap = union_ex(polyWithoutOverlap, bottom_expolygons);
            this->fill_no_overlap->insert(this->fill_no_overlap->end(), polyWithoutOverlap.begin(), polyWithoutOverlap.end());
        }
    }
}

bool PerimeterGeneratorLoop::is_internal_contour() const
{
    // An internal contour is a contour containing no other contours
    if (! this->is_contour)
        return false;
    for (const PerimeterGeneratorLoop &loop : this->children)
        if (loop.is_contour)
            return false;
    return true;
}

// ORCA: Arachne drops features below min_feature_size, classic builds nothing thinner than a third of the
// nozzle. Both describe the layer below, a union of regions sharing neither nozzle nor generator, so every
// ambiguity resolves low: it may keep a sliver that was never printed, but it never drops one that was.
ExPolygons PerimeterGenerator::printable_slices(const ExPolygons &slices) const
{
    double min_width = *std::min_element(print_config->nozzle_diameter.values.begin(),
                                         print_config->nozzle_diameter.values.end()) / 3.;
    if (object_config->wall_generator.value == PerimeterGeneratorType::Arachne) {
        // EdgeSlicer, Fine detail: the region's limit, which Fine text lowers (resolves low, as above).
        const Arachne::WallToolPathsParams params = Arachne::make_paths_params(layer_id, *object_config, *print_config, config);
        const double min_feature_size = params.thin_feature_size > 0.f ?
            FineDetail::effective_thin_feature_size(params.thin_feature_size, params.min_feature_size) : params.min_feature_size;
        // Spiral vase can put a classic layer under an Arachne one, so there both limits apply.
        min_width = print_config->spiral_mode ? std::min(min_width, min_feature_size) : min_feature_size;
    }
    return min_width > EPSILON ? opening_ex(slices, float(scale_(min_width / 2.))) : slices;
}

bool PerimeterGenerator::outer_walls_first_for_brim() const
{
    return layer_id == 0 && brim_puts_outer_walls_first(object_config->brim_type.value, object_config->brim_width.value);
}

bool brim_puts_outer_walls_first(BrimType brim_type, double brim_width)
{
    // Edge has no btLeadingEdgeOnly. Keep only Outer only, matching Edge's previous first-layer rule.
    return brim_width > 0 && brim_type == btOuterOnly;
}

std::vector<Polygons> PerimeterGenerator::generate_lower_polygons_series(float width)
{
    float nozzle_diameter = nozzle_diameter_for_filament(*print_config, unsigned(config->wall_filament.value));
    float start_offset = -0.5 * width;
    float end_offset = 0.5 * nozzle_diameter;

    assert(overhang_sampling_number >= 3);
    // generate offsets
    std::vector<float> offset_series;
    offset_series.reserve(2);

     offset_series.push_back(start_offset + 0.5 * (end_offset - start_offset) / (overhang_sampling_number - 1));
     offset_series.push_back(end_offset);
    std::vector<Polygons> lower_polygons_series;
    if (this->lower_slices == NULL) {
        return lower_polygons_series;
    }

    // offset expolygon to generate series of polygons
    for (int i = 0; i < offset_series.size(); i++) {
        lower_polygons_series.emplace_back(offset(*this->lower_slices, float(scale_(offset_series[i]))));
    }
    return lower_polygons_series;
}

}
