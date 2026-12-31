#include "../ClipperUtils.hpp"
#include "../ExPolygon.hpp"
#include "../Surface.hpp"
#include "../VariableWidth.hpp"
#include "Algorithm/LineSplit.hpp"
#include "Arachne/WallToolPaths.hpp"

#include "FillConcentric.hpp"
#include "FillCornerSmoothing.hpp"
#include <algorithm>
#include <limits>
#include <libslic3r/ShortestPath.hpp>

namespace Slic3r {

void FillConcentric::_fill_surface_single(
    const FillParams                &params, 
    unsigned int                     thickness_layers,
    const std::pair<float, Point>   &direction, 
    ExPolygon                        expolygon,
    Polylines                       &polylines_out)
{
    // no rotation is supported for this infill pattern
    BoundingBox bounding_box = expolygon.contour.bounding_box();
    
    coord_t min_spacing = scale_(this->spacing);
    coord_t distance = coord_t(min_spacing / params.density);
    // A non-positive step never shrinks the region, so the inset loop below would not end.
    if (min_spacing <= 0 || distance <= 0)
        return;

    if (params.density > 0.9999f && !params.dont_adjust) {
        distance = this->_adjust_solid_spacing(bounding_box.size()(0), distance);
        this->spacing = unscale<double>(distance);
    }

    // EdgeSlicer: no multiline contraction here (upstream's came with #11435, which we lack), so the
    // region the rounded corners must stay inside is the surface itself.
    const ExPolygons contracted { expolygon };
    Polygons   loops = to_polygons(expolygon);
    ExPolygons last { std::move(expolygon) };
    while (! last.empty()) {
        last = offset2_ex(last, -(distance + min_spacing/2), +min_spacing/2);
        append(loops, to_polygons(last));
    }

    // Orca: round the corners of the loops. Unlike the other patterns these are never clipped to the
    // fill region - they are its offsets - so a corner may only be rounded where the curve replacing it
    // stays inside. Rounding cuts toward the inside of the turn, which around a hole, at a concave
    // feature or across a thin region is outside the fill and would put the extrusion over a wall.
    // The reach is capped at half the distance between two loops as well: a loop is as long as the
    // object, and a corner cut by half of its side would swallow the neighbouring loops.
    auto corner_stays_inside = [&contracted](const Vec2d &from, const Vec2d &to) {
        // The straight chord between the ends of the curve is the deepest the curve can cut.
        for (const double t : { 0.25, 0.5, 0.75 }) {
            const Vec2d  sample = from + t * (to - from);
            const Point  point(coord_t(sample.x()), coord_t(sample.y()));
            if (std::none_of(contracted.begin(), contracted.end(),
                             [&point](const ExPolygon &region) { return region.contains(point); }))
                return false;
        }
        return true;
    };
    smooth_polygons_corners(loops, params.corner_smoothing(), 0.5 * distance, corner_stays_inside);

    // generate paths from the outermost to the innermost, to avoid
    // adhesion problems of the first central tiny loops
    loops = union_pt_chained_outside_in(loops);

    // Orca: an outward fill order prints the innermost loops first instead.
    if (params.fill_order == SurfaceFillOrder::Outward)
        std::reverse(loops.begin(), loops.end());
    
    // split paths using a nearest neighbor search
    const BridgeLoopStart start_index(expolygon, params, min_spacing);
    size_t iPathFirst = polylines_out.size();
    Point last_pos(0, 0);
    for (const Polygon &loop : loops) {
        polylines_out.emplace_back(loop.split_at_index(start_index(loop.points, last_pos)));
        last_pos = polylines_out.back().last_point();
    }

    // clip the paths to prevent the extruder from getting exactly on the first point of the loop
    // Keep valid paths only.
    size_t j = iPathFirst;
    for (size_t i = iPathFirst; i < polylines_out.size(); ++ i) {
        polylines_out[i].clip_end(this->loop_clipping);
        if (polylines_out[i].is_valid()) {
            if (j < i)
                polylines_out[j] = std::move(polylines_out[i]);
            ++ j;
        }
    }
    if (j < polylines_out.size())
        polylines_out.erase(polylines_out.begin() + j, polylines_out.end());
    //TODO: return ExtrusionLoop objects to get better chained paths,
    // otherwise the outermost loop starts at the closest point to (0, 0).
    // We want the loops to be split inside the G-code generator to get optimum path planning.
}

BridgeLoopStart::BridgeLoopStart(const ExPolygon &surface, const FillParams &params, coord_t spacing) : m_tolerance(0.5 * spacing)
{
    if (params.extrusion_role == erBridgeInfill && params.lower_slices != nullptr)
        m_support = AABBTreeLines::LinesDistancer<Line>(to_lines(
            ClipperUtils::clip_clipper_polygons_with_subject_bbox(*params.lower_slices, get_extents(surface).inflated(scaled<double>(5.)))));
}

int BridgeLoopStart::operator()(const Points &loop, const Point &nearest_to) const
{
    if (m_support.get_lines().empty())
        return nearest_to.nearest_point_index(loop);
    std::vector<double> distances;
    distances.reserve(loop.size());
    for (const Point &point : loop)
        distances.emplace_back(std::max(0., double(m_support.distance_from_lines<true>(point))));
    const double limit = *std::min_element(distances.begin(), distances.end()) + m_tolerance;
    int          start = 0;
    double       best  = std::numeric_limits<double>::max();
    for (size_t i = 0; i < loop.size(); ++ i)
        if (const double d = (loop[i] - nearest_to).cast<double>().squaredNorm(); distances[i] <= limit && d < best) {
            best  = d;
            start = int(i);
        }
    return start;
}

void FillConcentric::_fill_surface_single(const FillParams& params,
    unsigned int                   thickness_layers,
    const std::pair<float, Point>& direction,
    ExPolygon                      expolygon,
    ThickPolylines& thick_polylines_out)
{
    assert(params.use_arachne);
    assert(this->print_config != nullptr && this->print_object_config != nullptr);

    // no rotation is supported for this infill pattern
    Point   bbox_size = expolygon.contour.bounding_box().size();
    coord_t min_spacing = scaled<coord_t>(this->spacing);
    if (min_spacing <= 0)
        return;

    // Orca: the loops of a bridge are fitted at any density, as gaps between them would be holes in it.
    const bool bridge = is_bridge(params.extrusion_role);
    if (bridge || (params.density > 0.9999f && !params.dont_adjust)) {
        const double density = bridge ? params.density : 1.;
        const coord_t fit_spacing = density == 1. ? min_spacing : coord_t(min_spacing / density);
        coord_t                loops_count = std::max(bbox_size.x(), bbox_size.y()) / fit_spacing + 1;
        Polygons               polygons = offset(expolygon, float(fit_spacing) / 2.f);

        double min_nozzle_diameter = min_physical_nozzle_diameter(*print_config); // P4: rack nozzles count too
        if (density != 1.)
            min_nozzle_diameter /= density;
        Arachne::WallToolPathsParams input_params;
        input_params.min_bead_width = 0.85 * min_nozzle_diameter;
        input_params.min_feature_size = 0.25 * min_nozzle_diameter;
        input_params.wall_transition_length = 1.0 * min_nozzle_diameter;
        input_params.wall_transition_angle = 10;
        input_params.wall_transition_filter_deviation = 0.25 * min_nozzle_diameter;
        input_params.wall_distribution_count = 1;

        Arachne::WallToolPaths wallToolPaths(polygons, fit_spacing, fit_spacing, loops_count, 0, params.layer_height, input_params);

        std::vector<Arachne::VariableWidthLines>    loops = wallToolPaths.getToolPaths();
        if (density != 1.)
            for (Arachne::VariableWidthLines &lines : loops)
                for (Arachne::ExtrusionLine &line : lines)
                    for (Arachne::ExtrusionJunction &junction : line.junctions)
                        junction.w = coord_t(junction.w * density);
        std::vector<const Arachne::ExtrusionLine*> all_extrusions;
        for (Arachne::VariableWidthLines& loop : loops) {
            if (loop.empty())
                continue;
            for (const Arachne::ExtrusionLine& wall : loop)
                all_extrusions.emplace_back(&wall);
        }

        // Orca: a forced fill order prints the loops in strictly monotonic depth order so
        // that surfaces broken up by holes or slots cannot hop outward and back inward.
        const bool forced_fill_order = params.fill_order != SurfaceFillOrder::Default;
        if (forced_fill_order) {
            const bool outward = params.fill_order == SurfaceFillOrder::Outward;
            std::stable_sort(all_extrusions.begin(), all_extrusions.end(),
                             [outward](const Arachne::ExtrusionLine *a, const Arachne::ExtrusionLine *b) {
                                 return outward ? a->inset_idx > b->inset_idx : a->inset_idx < b->inset_idx;
                             });
        }

        // Split paths using a nearest neighbor search.
        const BridgeLoopStart start_index(expolygon, params, min_spacing);
        size_t firts_poly_idx = thick_polylines_out.size();
        Point  last_pos(0, 0);
        for (const Arachne::ExtrusionLine* extrusion : all_extrusions) {
            if (extrusion->empty())
                continue;

            ThickPolyline thick_polyline = Arachne::to_thick_polyline(*extrusion);
            if (extrusion->is_closed)
                thick_polyline.start_at_index(start_index(thick_polyline.points, last_pos));
            thick_polylines_out.emplace_back(std::move(thick_polyline));
            last_pos = thick_polylines_out.back().last_point();
        }

        // clip the paths to prevent the extruder from getting exactly on the first point of the loop
        // Keep valid paths only.
        size_t j = firts_poly_idx;
        for (size_t i = firts_poly_idx; i < thick_polylines_out.size(); ++i) {
            thick_polylines_out[i].clip_end(this->loop_clipping);
            if (thick_polylines_out[i].is_valid()) {
                if (j < i)
                    thick_polylines_out[j] = std::move(thick_polylines_out[i]);
                ++j;
            }
        }
        if (j < thick_polylines_out.size())
            thick_polylines_out.erase(thick_polylines_out.begin() + int(j), thick_polylines_out.end());

        if (!forced_fill_order)
            reorder_by_shortest_traverse(thick_polylines_out);
    }
    else {
        Polylines polylines;
        this->_fill_surface_single(params, thickness_layers, direction, expolygon, polylines);
        append(thick_polylines_out, to_thick_polylines(std::move(polylines), min_spacing));
    }
}

// The pieces of the loop outside of the holes, lengthened where it was cut. With ends at most max_gap apart it is closed.
static ThickPolylines cut_loop(const ThickPolyline &loop, const ExPolygons &holes, double lengthen, double max_gap)
{
    const Algorithm::SplittedLine split = Algorithm::split_line(loop.points, holes, false);
    if (split.empty())
        return { loop };

    auto width_at = [&loop](const Point &point, size_t segment) {
        const Point &a      = loop.points[segment];
        const double length = (loop.points[segment + 1] - a).cast<double>().norm();
        const double t      = std::min(1., (point - a).cast<double>().norm() / std::max(1., length));
        return loop.width[2 * segment] + t * (loop.width[2 * segment + 1] - loop.width[2 * segment]);
    };
    ThickPolylines pieces;
    bool           in_hole = true;
    for (size_t i = 0; i + 1 < split.size(); ++ i) {
        const Point &from = split[i].p;
        const Point &to   = split[i + 1].p;
        if (split[i].clipped)
            in_hole = true;
        else if (from != to) {
            if (in_hole) {
                pieces.emplace_back();
                pieces.back().points.emplace_back(from);
                in_hole = false;
            }
            const size_t segment = std::min(split[i].get_src_index(), loop.points.size() - 2);
            pieces.back().points.emplace_back(to);
            pieces.back().width.emplace_back(width_at(from, segment));
            pieces.back().width.emplace_back(width_at(to, segment));
        }
    }

    const Point &start = loop.first_point();
    const Point &end   = loop.last_point();
    // The start of a closed loop is no reason to cut it there too.
    if (pieces.size() > 1 && pieces.front().first_point() == start && pieces.back().last_point() == end &&
        (end - start).cast<double>().norm() <= max_gap) {
        ThickPolyline &last  = pieces.back();
        ThickPolyline &first = pieces.front();
        if (start == end)
            last.points.pop_back();
        else {
            last.width.emplace_back(last.width.back());
            last.width.emplace_back(first.width.front());
        }
        append(last.points, first.points);
        append(last.width, first.width);
        pieces.erase(pieces.begin());
    }

    for (ThickPolyline &piece : pieces) {
        if (piece.first_point() != start) {
            piece.extend_start(lengthen);
            piece.width.insert(piece.width.begin(), 2, piece.width.front());
        }
        if (piece.last_point() != end) {
            piece.extend_end(lengthen);
            piece.width.insert(piece.width.end(), 2, piece.width.back());
        }
    }
    return pieces;
}

// Orders the pieces of a loop along it, starting from the end of a piece nearest to the point.
static void start_nearest_to(ThickPolylines &pieces, const Point &point)
{
    size_t nearest  = 0;
    bool   from_end = false;
    double best     = std::numeric_limits<double>::max();
    for (size_t i = 0; i < pieces.size(); ++ i)
        for (const bool end : { false, true })
            if (const double d = ((end ? pieces[i].last_point() : pieces[i].first_point()) - point).cast<double>().squaredNorm(); d < best) {
                best     = d;
                nearest  = i;
                from_end = end;
            }
    if (from_end) {
        std::reverse(pieces.begin(), pieces.end());
        for (ThickPolyline &piece : pieces)
            piece.reverse();
        nearest = pieces.size() - 1 - nearest;
    }
    std::rotate(pieces.begin(), pieces.begin() + nearest, pieces.end());
}

// Orders the lines by the shortest path.
static ThickPolylines chain_lines(ThickPolylines &&lines)
{
    ExtrusionPaths paths;
    paths.reserve(lines.size());
    for (const ThickPolyline &line : lines) {
        // Edge: ExtrusionPath::polyline is Point-based (Orca uses Point3).
        paths.emplace_back(erNone);
        paths.back().polyline.append(line.first_point());
        paths.back().polyline.append(line.last_point());
    }
    ThickPolylines out;
    out.reserve(lines.size());
    for (const auto &[idx, reversed] : chain_extrusion_paths(paths)) {
        out.emplace_back(std::move(lines[idx]));
        if (reversed)
            out.back().reverse();
    }
    return out;
}

ThickPolylines FillContourConcentric::cut_at_holes(ThickPolylines &&loops, const ExPolygon &region, SurfaceFillOrder fill_order) const
{
    Polygons holes = region.holes;
    polygons_reverse(holes);
    const ExPolygons grown = offset_ex(holes, float(scale_(0.5 * this->spacing - this->overlap)));
    if (grown.empty())
        return std::move(loops);

    ThickPolylines out;
    for (const ThickPolyline &loop : loops) {
        // The pieces end as close to the hole as rectilinear lines do.
        ThickPolylines pieces = cut_loop(loop, grown, scale_(0.45 * this->spacing), this->loop_clipping + SCALED_EPSILON);
        const bool     whole  = pieces.size() == 1 && pieces.front().points == loop.points;
        if (fill_order != SurfaceFillOrder::Default && ! whole && ! out.empty())
            start_nearest_to(pieces, out.back().last_point());
        append(out, std::move(pieces));
    }
    return fill_order == SurfaceFillOrder::Default ? chain_lines(std::move(out)) : out;
}

Polylines FillContourConcentric::fill_surface(const Surface *surface, const FillParams &params)
{
    const Surface        contour(*surface, ExPolygon(surface->expolygon.contour));
    Polylines            loops = FillConcentric::fill_surface(&contour, params);
    const ThickPolylines cut   = this->cut_at_holes(to_thick_polylines(std::move(loops), scale_(this->spacing)), surface->expolygon, params.fill_order);
    return Polylines(cut.begin(), cut.end());
}

ThickPolylines FillContourConcentric::fill_surface_arachne(const Surface *surface, const FillParams &params)
{
    const Surface contour(*surface, ExPolygon(surface->expolygon.contour));
    return this->cut_at_holes(FillConcentric::fill_surface_arachne(&contour, params), surface->expolygon, params.fill_order);
}

} // namespace Slic3r
