#include "AABBTreeIndirect.hpp"
#include "AdaptiveLayerMerge.hpp"
#include "AutoDrop.hpp"
#include "Exception.hpp"
#include "Print.hpp"
#include "ConsistentLayerTimeInfill.hpp"
#include "DeterminismDump.hpp"
#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "ElephantFootCompensation.hpp"
#include "FineDetail.hpp"
#include "Geometry.hpp"
#include "I18N.hpp"
#include "Layer.hpp"
#include "LocalesUtils.hpp"
#include "MixedFilament.hpp"
#include "MixedSublayer.hpp"
#include "MutablePolygon.hpp"
#include "PerimeterGenerator.hpp"
#include "PrintConfig.hpp"
#include "NozzleProcess.hpp"
#include "Support/SupportMaterial.hpp"
#include "Support/SupportOverlapCheck.hpp"
#include "Support/SupportSpotsGenerator.hpp"
#include "Support/TreeSupport.hpp"
#include "Surface.hpp"
#include "Slicing.hpp"
#include "Tesselate.hpp"
#include "TriangleMeshSlicer.hpp"
#include "Utils.hpp"
#include "ContourZ.hpp"
#include "CurvedTops.hpp"
#include "SLA/IndexedMesh.hpp"
#include "Support/Stabilizers.hpp"
#include "Support/Fins.hpp"
#include "Support/FinWalls.hpp"
#include "Support/SupportAnchors.hpp"
#include "Support/BrimFins.hpp"
#include "ExtruderAreas.hpp"
#include "Fill/FillAdaptive.hpp"
#include "Fill/Fill.hpp"
#include "Fill/FillLightning.hpp"
#include "Format/STL.hpp"
#include "Fill/AdaptiveInfillField.hpp"
#include "Fill/UnderTopInfill.hpp"
#include "format.hpp"
#include "LocalesUtils.hpp"

#include <algorithm>
#include <float.h>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/concurrent_vector.h>
#include <oneapi/tbb/parallel_for.h>
#include <optional>
#include <string_view>
#include <utility>

#include <boost/log/trivial.hpp>
#include <Eigen/Core>

#include <tbb/parallel_for.h>
#include <tbb/spin_mutex.h>

#include <Shiny/Shiny.h>

using namespace std::literals;

//! macro used to mark string used at localization,
//! return same string
#define L(s) Slic3r::I18N::translate(s)

// #define PRINT_OBJECT_TIMING

#ifdef PRINT_OBJECT_TIMING
    // time limit for one ClipperLib operation (union / diff / offset), in ms
    #define PRINT_OBJECT_TIME_LIMIT_DEFAULT 50
    #include <boost/current_function.hpp>
    #include "Timer.hpp"
    #define PRINT_OBJECT_TIME_LIMIT_SECONDS(limit) Timing::TimeLimitAlarm time_limit_alarm(uint64_t(limit) * 1000000000l, BOOST_CURRENT_FUNCTION)
    #define PRINT_OBJECT_TIME_LIMIT_MILLIS(limit) Timing::TimeLimitAlarm time_limit_alarm(uint64_t(limit) * 1000000l, BOOST_CURRENT_FUNCTION)
#else
    #define PRINT_OBJECT_TIME_LIMIT_SECONDS(limit) do {} while(false)
    #define PRINT_OBJECT_TIME_LIMIT_MILLIS(limit) do {} while(false)
#endif // PRINT_OBJECT_TIMING

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
#define SLIC3R_DEBUG
#endif

// #define SLIC3R_DEBUG
// Make assert active if SLIC3R_DEBUG
#ifdef SLIC3R_DEBUG
    #undef NDEBUG
    #define DEBUG
    #define _DEBUG
    #include "SVG.hpp"
    #undef assert
    #include <cassert>
#endif

namespace Slic3r {

// Constructor is called from the main thread, therefore all Model / ModelObject / ModelIntance data are valid.
PrintObject::PrintObject(Print* print, ModelObject* model_object, const Transform3d& trafo, PrintInstances&& instances) :
    PrintObjectBaseWithState(print, model_object),
    m_trafo(trafo),
    // BBS
    m_tree_support_preview_cache(nullptr)
{
    // Compute centering offet to be applied to our meshes so that we work with smaller coordinates
    // requiring less bits to represent Clipper coordinates.

	// Snug bounding box of a rotated and scaled object by the 1st instantion, without the instance translation applied.
	// The instances usually share the transformation matrix with the exception of translation in XY and rotation by Z,
	// therefore a bounding box from 1st instance of a ModelObject is good enough for calculating the object center,
	// snug height and an approximate bounding box in XY.
    // Edge: a copy of another size or tilt is measured by itself.
    const ModelInstance &own_instance = *instances.front().model_instance;
    const bool     own_shape   = !Geometry::same_shape_up_to_z_rotation(model_object->instances.front()->get_matrix(), own_instance.get_matrix());
    BoundingBoxf3  bbox        = own_shape ? model_object->instance_bounding_box(own_instance, true) : model_object->raw_bounding_box();
    Vec3d 		   bbox_center = bbox.center();
    
	// We may need to rotate the bbox / bbox_center from the original instance to the current instance.
	double z_diff = own_shape ? 0. : Geometry::rotation_diff_z(model_object->instances.front()->get_rotation(), own_instance.get_rotation());
	if (std::abs(z_diff) > EPSILON) {
		auto z_rot  = Eigen::AngleAxisd(z_diff, Vec3d::UnitZ());
		bbox 		= bbox.transformed(Transform3d(z_rot));
		bbox_center = (z_rot * bbox_center).eval();
	}

    // Center of the transformed mesh (without translation).
    m_center_offset = Point::new_scale(bbox_center.x(), bbox_center.y());
    // Size of the transformed mesh. This bounding may not be snug in XY plane, but it is snug in Z.
    m_size = (bbox.size() * (1. / SCALING_FACTOR)).cast<coord_t>();
    m_max_z = scaled((own_shape ? model_object->instance_bounding_box(own_instance) : model_object->instance_bounding_box(0)).max(2));

    this->set_instances(std::move(instances));
}

PrintObject::~PrintObject()
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, m_shared_object %2%")%this%m_shared_object;
    if (m_shared_regions && -- m_shared_regions->m_ref_cnt == 0) delete m_shared_regions;
    clear_layers();
    clear_support_layers();
}

PrintBase::ApplyStatus PrintObject::set_instances(PrintInstances &&instances)
{
    for (PrintInstance &i : instances)
    	// Add the center offset, which will be subtracted from the mesh when slicing.
    	i.shift += m_center_offset;
    // Invalidate and set copies.
    PrintBase::ApplyStatus status = PrintBase::APPLY_STATUS_UNCHANGED;
    bool equal_length = instances.size() == m_instances.size();
    bool equal = equal_length && std::equal(instances.begin(), instances.end(), m_instances.begin(),
    	[](const PrintInstance& lhs, const PrintInstance& rhs) { return lhs.model_instance == rhs.model_instance && lhs.shift == rhs.shift; });
    if (! equal) {
        status = PrintBase::APPLY_STATUS_CHANGED;
        // Orca #17680: tree supports stay inside the bed shape, which they place at the first instance,
        // so after that one moved they kept the old position until a setting changed.
        const bool first_moved = instances.empty() || m_instances.empty() || instances.front().shift != m_instances.front().shift;
        const bool support_follows_instances = this->has_support_material() && is_tree(m_config.support_type.value) && first_moved;
        if ((support_follows_instances && this->invalidate_step(posSupportMaterial)) ||
            m_print->invalidate_steps({ psSkirtBrim, psGCodeExport }) ||
            (! equal_length && m_print->invalidate_step(psWipeTower)))
            status = PrintBase::APPLY_STATUS_INVALIDATED;
        // Shared tool pass S3: the plate ordering's groups were planned with the objects where they stood (the clearance
        // between them and to the tower), so they are planned again.
        if (m_print->tool_ordering().shared_pass().watches_positions && m_print->invalidate_step(psWipeTower))
            status = PrintBase::APPLY_STATUS_INVALIDATED;
        m_instances = std::move(instances);
	    for (PrintInstance &i : m_instances)
	    	i.print_object = this;
    }
    return status;
}

std::vector<std::reference_wrapper<const PrintRegion>> PrintObject::all_regions() const
{
    std::vector<std::reference_wrapper<const PrintRegion>> out;
    if(!m_shared_regions)
        return out;
        
    out.reserve(m_shared_regions->all_regions.size());
    for (const std::unique_ptr<Slic3r::PrintRegion> &region : m_shared_regions->all_regions)
        out.emplace_back(*region.get());
    return out;
}

Polygons create_polyholes(const Point center, const coord_t radius, const coord_t nozzle_diameter, bool multiple, int max_edges)
{
    // n = max(round(2 * d), 3); // for 0.4mm nozzle
    // Three edges at the least whatever max_edges says: the setting's minimum of 3 is held by the settings page alone,
    // and a project or a config file can carry less (2 gives a polygon of two points, 0 none, a negative number
    // is taken for a very large one).
    size_t nb_edges = (size_t)std::max(3, std::min(max_edges, std::max(3, (int)std::round(4.0 * unscaled(radius) * 0.4 / unscaled(nozzle_diameter)))));
    // cylinder(h = h, r = d / cos (180 / n), $fn = n);
    //create x polyholes by rotation if multiple
    int nb_polyhole = 1;
    float rotation = 0;
    if (multiple) {
        nb_polyhole = 5;
        rotation = 2 * float(PI) / (nb_edges * nb_polyhole);
    }
    Polygons list;
    for (int i_poly = 0; i_poly < nb_polyhole; i_poly++)
        list.emplace_back();
    for (int i_poly = 0; i_poly < nb_polyhole; i_poly++) {
        Polygon& pts = (((i_poly % 2) == 0) ? list[i_poly / 2] : list[(nb_polyhole + 1) / 2 + i_poly / 2]);
        const float new_radius = radius / float(std::cos(PI / nb_edges));
        for (size_t i_edge = 0; i_edge < nb_edges; ++i_edge) {
            float angle = rotation * i_poly + (float(PI) * 2 * (float)i_edge) / nb_edges;
            // The corner is worked out in float as it was; the center is added to it as a whole number. Added in
            // float (which is what coord_t + float is), the center lost its low bits: a float holds every eighth
            // unit at 100 mm from the object's origin.
            pts.points.emplace_back(center.x() + coord_t(std::round(new_radius * std::cos(angle))),
                                    center.y() + coord_t(std::round(new_radius * std::sin(angle))));
        }
        pts.make_clockwise();
    }
    //alternate
    return list;
}

// Whether a hole, given clockwise as a layer holds it, is convex: gone round clockwise it never turns left.
// A point that rounding has left a unit or two to the wrong side of the line through its neighbours is no dent
// (the compensations put points along the flats of a large hole): a left turn counts once the point stands
// SCALED_EPSILON off that line.
bool polyhole_is_convex(const Polygon &hole)
{
    const Points &pts = hole.points;
    for (size_t i = 0; i < pts.size(); ++i) {
        const Point &before = pts[(i + pts.size() - 1) % pts.size()];
        const Point &at     = pts[i];
        const Point &after  = pts[(i + 1) % pts.size()];
        // The cross product is the length of the chord from `before` to `after` times how far `at` stands off it.
        const double cross = cross2(Vec2d((at - before).cast<double>()), Vec2d((after - at).cast<double>()));
        if (cross > 0. && cross > SCALED_EPSILON * (after - before).cast<double>().norm())
            return false;
    }
    return true;
}

// Detect and convert holes to polyholes, implementation is ported from SuperSlicer
void PrintObject::_transform_hole_to_polyholes()
{
    // get all circular holes for each layer
    // the id is center-diameter-extruderid
    //the tuple is Point center; float diameter_max; int extruder_id; coord_t max_variation; bool twist; int max_edges;
    std::vector<std::vector<std::pair<std::tuple<Point, float, int, coord_t, bool, int>, Polygon*>>> layerid2center;
    for (size_t i = 0; i < this->m_layers.size(); i++) layerid2center.emplace_back();
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0, m_layers.size()),
        [this, &layerid2center](const tbb::blocked_range<size_t>& range) {
        for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
            m_print->throw_if_canceled();
            Layer* layer = m_layers[layer_idx];
            for (size_t region_idx = 0; region_idx < layer->m_regions.size(); ++region_idx)
            {
                if (layer->m_regions[region_idx]->region().config().hole_to_polyhole) {
                    for (Surface& surf : layer->m_regions[region_idx]->slices.surfaces) {
                        for (Polygon& hole : surf.expolygon.holes) {
                            //test if convex (as it's clockwise bc it's a hole, we have to do the opposite)
                            // convex_points(PI) was asked for here and is always empty: it lists the points that turn
                            // left by more than the angle given, and no turn is by more than a half circle.
                            if (hole.points.size() > 8 && polyhole_is_convex(hole)) {
                                // Computing circle center
                                Point center = hole.centroid();
                                double diameter_min = std::numeric_limits<float>::max(), diameter_max = 0;
                                double diameter_sum = 0;
                                for (int i = 0; i < hole.points.size(); ++i) {
                                    double dist = hole.points[i].distance_to(center);
                                    diameter_min = std::min(diameter_min, dist);
                                    diameter_max = std::max(diameter_max, dist);
                                    diameter_sum += dist;
                                }
                                //also use center of lines to check it's not a rectangle
                                double diameter_line_min = std::numeric_limits<float>::max(), diameter_line_max = 0;
                                Lines hole_lines = hole.lines();
                                for (Line l : hole_lines) {
                                    Point midline = (l.a + l.b) / 2;
                                    double dist = center.distance_to(midline);
                                    diameter_line_min = std::min(diameter_line_min, dist);
                                    diameter_line_max = std::max(diameter_line_max, dist);
                                }


                                // SCALED_EPSILON was a bit too harsh. Now using a config, as some may want some harsh setting and some don't.
                                coord_t max_variation = std::max(SCALED_EPSILON, scale_(this->m_layers[layer_idx]->m_regions[region_idx]->region().config().hole_to_polyhole_threshold.get_abs_value(unscaled(diameter_sum / hole.points.size()))));
                                bool twist = this->m_layers[layer_idx]->m_regions[region_idx]->region().config().hole_to_polyhole_twisted.value;
                                int max_edges = this->m_layers[layer_idx]->m_regions[region_idx]->region().config().hole_to_polyhole_max_edges.value;
                                if (diameter_max - diameter_min < max_variation * 2 && diameter_line_max - diameter_line_min < max_variation * 2) {
                                    layerid2center[layer_idx].emplace_back(
                                        std::tuple<Point, float, int, coord_t, bool, int>{center, diameter_max, layer->m_regions[region_idx]->region().config().wall_filament.value, max_variation, twist, max_edges}, & hole);
                                }
                            }
                        }
                    }
                }
            }
            // for layer->slices, it will be also replaced later.
        }
    });
    //sort holes per center-diameter
    // A multimap: a hole that stops being round for some layers and is round again further up makes two runs
    // with one and the same id, and both are to be converted. A map kept the first and dropped the rest.
    std::multimap<std::tuple<Point, float, int, coord_t, bool, int>, std::vector<std::pair<Polygon*, int>>> id2layerz2hole;

    //search & find hole that span at least X layers
    const size_t min_nb_layers = 2;
    for (size_t layer_idx = 0; layer_idx < this->m_layers.size(); ++layer_idx) {
        for (size_t hole_idx = 0; hole_idx < layerid2center[layer_idx].size(); ++hole_idx) {
            //get all other same polygons
            std::tuple<Point, float, int, coord_t, bool, int>& id = layerid2center[layer_idx][hole_idx].first;
            float max_z = layers()[layer_idx]->print_z;
            std::vector<std::pair<Polygon*, int>> holes;
            holes.emplace_back(layerid2center[layer_idx][hole_idx].second, layer_idx);
            for (size_t search_layer_idx = layer_idx + 1; search_layer_idx < this->m_layers.size(); ++search_layer_idx) {
                if (layers()[search_layer_idx]->print_z - layers()[search_layer_idx]->height - max_z > EPSILON) break;
                //search an other polygon with same id
                for (size_t search_hole_idx = 0; search_hole_idx < layerid2center[search_layer_idx].size(); ++search_hole_idx) {
                    std::tuple<Point, float, int, coord_t, bool, int>& search_id = layerid2center[search_layer_idx][search_hole_idx].first;
                    if (std::get<2>(id) == std::get<2>(search_id)
                        && std::get<0>(id).distance_to(std::get<0>(search_id)) < std::get<3>(id)
                        && std::abs(std::get<1>(id) - std::get<1>(search_id)) < std::get<3>(id)
                        ) {
                        max_z = layers()[search_layer_idx]->print_z;
                        holes.emplace_back(layerid2center[search_layer_idx][search_hole_idx].second, search_layer_idx);
                        layerid2center[search_layer_idx].erase(layerid2center[search_layer_idx].begin() + search_hole_idx);
                        search_hole_idx--;
                        break;
                    }
                }
            }
            //check if strait hole or first layer hole (cause of first layer compensation)
            if (holes.size() >= min_nb_layers || (holes.size() == 1 && holes[0].second == 0)) {
                id2layerz2hole.emplace(std::move(id), std::move(holes));
            }
        }
    }
    //create a polyhole per id and replace holes points by it.
    for (auto entry : id2layerz2hole) {
        Polygons polyholes = create_polyholes(std::get<0>(entry.first), std::get<1>(entry.first), scale_(nozzle_diameter_for_filament(print()->config(), unsigned(std::get<2>(entry.first)))), std::get<4>(entry.first), std::get<5>(entry.first));
        for (auto& poly_to_replace : entry.second) {
            Polygon polyhole = polyholes[poly_to_replace.second % polyholes.size()];
            //search the clone in layers->slices
            for (ExPolygon& explo_slice : m_layers[poly_to_replace.second]->lslices) {
                for (Polygon& poly_slice : explo_slice.holes) {
                    if (poly_slice.points == poly_to_replace.first->points) {
                        poly_slice.points = polyhole.points;
                    }
                }
            }
            // copy
            poly_to_replace.first->points = polyhole.points;
        }
    }
}

// 1) Merges typed region slices into stInternal type.
// 2) Increases an "extra perimeters" counter at region slices where needed.
// 3) Generates perimeters, gap fills and fill regions (fill regions of type stInternal).
// EdgeSlicer, curved tops: written on the slicing thread, read by Print::apply() under the state mutex.
void PrintObject::set_curved_tops_clipped(bool clipped)
{
    std::scoped_lock<std::mutex> lock(PrintObjectBase::state_mutex(m_print));
    m_curved_tops_clipped = clipped;
}

void PrintObject::set_curved_tops_guard_inputs_used(std::string inputs)
{
    std::scoped_lock<std::mutex> lock(PrintObjectBase::state_mutex(m_print));
    m_curved_tops_guard_inputs = std::move(inputs);
}

// Orca #17382: see Layer::anchor_bridges_in_neighbours(). Applied to the untyped slices restored from the raw slices,
// so that the anchors follow the current wall widths. A layer only reads the lslices of the layers next to it, which
// this does not change.
template<typename ThrowOnCancel>
static void anchor_bridges_in_neighbours(const LayerPtrs &layers, ThrowOnCancel throw_on_cancel)
{
    tbb::parallel_for(tbb::blocked_range<size_t>(0, layers.size()),
        [&layers, &throw_on_cancel](const tbb::blocked_range<size_t> &range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
                throw_on_cancel();
                layers[layer_idx]->anchor_bridges_in_neighbours();
            }
        });
    throw_on_cancel();
}

void PrintObject::make_perimeters()
{
    // prerequisites
    this->slice();

    if (! this->set_started(posPerimeters))
        return;

    // Curved tops: the walls are regenerated whole here (the fills follow in posInfill, which this
    // step invalidates), so nothing an earlier curved-tops run cut is left.
    this->set_curved_tops_clipped(false);

    m_print->set_status(15, L("Generating walls"));
    BOOST_LOG_TRIVIAL(info) << "Generating walls..." << log_memory_info();

    // Revert the typed slices into untyped slices, together with the anchors handed to bridges by a previous run
    // (Orca #17382).
    for (Layer *layer : m_layers) {
        layer->restore_untyped_slices();
        m_print->throw_if_canceled();
    }
    m_typed_slices = false;
    anchor_bridges_in_neighbours(m_layers, [this]() { m_print->throw_if_canceled(); });

    // compare each layer to the one below, and mark those slices needing
    // one additional inner perimeter, like the top of domed objects-

    // this algorithm makes sure that at least one perimeter is overlapping
    // but we don't generate any extra perimeter if fill density is zero, as they would be floating
    // inside the object - infill_only_where_needed should be the method of choice for printing
    // hollow objects
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
        const PrintRegion &region = this->printing_region(region_id);
        //BBS: remove extra_perimeters, always false
        //if (! region.config().extra_perimeters || region.config().wall_loops == 0 || region.config().sparse_infill_density == 0 || this->layer_count() < 2)
            continue;

        BOOST_LOG_TRIVIAL(debug) << "Generating extra perimeters for region " << region_id << " in parallel - start";
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0, m_layers.size() - 1),
            [this, &region, region_id](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
                    m_print->throw_if_canceled();
                    LayerRegion &layerm                     = *m_layers[layer_idx]->get_region(region_id);
                    const LayerRegion &upper_layerm         = *m_layers[layer_idx+1]->get_region(region_id);
                    const Polygons upper_layerm_polygons    = to_polygons(upper_layerm.slices.surfaces);
                    // Filter upper layer polygons in intersection_ppl by their bounding boxes?
                    // my $upper_layerm_poly_bboxes= [ map $_->bounding_box, @{$upper_layerm_polygons} ];
                    const double total_loop_length      = total_length(upper_layerm_polygons);
                    const coord_t perimeter_spacing     = layerm.flow(frPerimeter).scaled_spacing();
                    const Flow ext_perimeter_flow       = layerm.flow(frExternalPerimeter);
                    const coord_t ext_perimeter_width   = ext_perimeter_flow.scaled_width();
                    const coord_t ext_perimeter_spacing = ext_perimeter_flow.scaled_spacing();

                    for (Surface &slice : layerm.slices.surfaces) {
                        for (;;) {
                            // compute the total thickness of perimeters
                            const coord_t perimeters_thickness = ext_perimeter_width/2 + ext_perimeter_spacing/2
                                + (region.config().wall_loops-1 + slice.extra_perimeters) * perimeter_spacing;
                            // define a critical area where we don't want the upper slice to fall into
                            // (it should either lay over our perimeters or outside this area)
                            const coord_t critical_area_depth = coord_t(perimeter_spacing * 1.5);
                            const Polygons critical_area = diff(
                                offset(slice.expolygon, float(- perimeters_thickness)),
                                offset(slice.expolygon, float(- perimeters_thickness - critical_area_depth))
                            );
                            // check whether a portion of the upper slices falls inside the critical area
                            const Polylines intersection = intersection_pl(to_polylines(upper_layerm_polygons), critical_area);
                            // only add an additional loop if at least 30% of the slice loop would benefit from it
                            if (total_length(intersection) <=  total_loop_length*0.3)
                                break;
                            /*
                            if (0) {
                                require "Slic3r/SVG.pm";
                                Slic3r::SVG::output(
                                    "extra.svg",
                                    no_arrows   => 1,
                                    expolygons  => union_ex($critical_area),
                                    polylines   => [ map $_->split_at_first_point, map $_->p, @{$upper_layerm->slices} ],
                                );
                            }
                            */
                            ++ slice.extra_perimeters;
                        }
                        #ifdef DEBUG
                            if (slice.extra_perimeters > 0)
                                printf("  adding %d more perimeter(s) at layer %zu\n", slice.extra_perimeters, layer_idx);
                        #endif
                    }
                }
            });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Generating extra perimeters for region " << region_id << " in parallel - end";
    }

    // Mixed nozzle diameters (BambuStudio v02.09.01.70 PrintObject.cpp:578-580): decide the layer-merge groups
    // before the walls are generated, since walls and infill share the grouping. A plate whose used filaments
    // print through a single nozzle diameter returns at the gate and leaves every region without patches.
    this->compute_adaptive_merge_groups();
    m_print->throw_if_canceled();
    // Mixed first slab, review S5: the planner's own word on a bed region left at a first layer too thin for its nozzle.
    // Print::validate() estimates the same before slicing; only what it did not warn about is added here.
    if (m_print->mixed_bed_first_layer().thin_nozzle <= 0.)
        for (const auto &[filament, nozzle] : m_bed_slab_thin_first_layers)
            // TRN %1% object name, %2% filament number, %3% first layer height, %4% nozzle size (mm).
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                Slic3r::format(_u8L("Object %1%: filament %2% prints the %3% mm first layer with a %4% mm nozzle, which is too thin "
                                    "for that nozzle to stick well. No first slab fits there: the part is one layer high on the bed, "
                                    "or thinner than that nozzle prints."),
                               this->model_object()->name, filament, float_to_string_decimal_point(m_layers.front()->height),
                               float_to_string_decimal_point(nozzle)));
    // Review S6 (lead decision): a part that starts inside another nozzle's bed slab, above the bed, loses its lowest layers
    // to the slab.
    for (const unsigned int filament : m_bed_slab_covered_filaments)
        // TRN %1% object name, %2% filament number.
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
            Slic3r::format(_u8L("Object %1%: filament %2% starts just above the bed, inside the first slab of a larger nozzle. Its "
                                "lowest layers there are printed by that slab. Start the part on the bed or above the slab."),
                           this->model_object()->name, filament));
    for (const ThinSharedLayers &thin : m_thin_shared_layers)
        // TRN %1% object name, %2% filament number, %3% layer height, %4% nozzle size, %5% filament number, %6% nozzle size (mm).
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
            Slic3r::format(_u8L("Object %1%: the walls of filament %2% print in %3% mm layers, too thin for its %4% mm nozzle. "
                                "Filament %5% prints other lines of the same part with a %6% mm nozzle, which cannot lay thicker "
                                "layers. Print that part with one nozzle size, or raise the layer height."),
                           this->model_object()->name, thin.filament, float_to_string_decimal_point(m_slicing_params.layer_height),
                           float_to_string_decimal_point(thin.nozzle), thin.finer_filament,
                           float_to_string_decimal_point(thin.finer_nozzle)));
    // Mixed color sublayer P3 (D9): Ratio rows split the band heights the merge just chose.
    const MixedRatioMergeStats merge_stats = this->adapt_local_z_ratio_plan_to_merge_bands();
    if (merge_stats.whole_bands > 0)
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
            Slic3r::format(L("Object %1%: %2% merged layer bands of a mixed color sublayer print in one colour each: no sub-layer "
                             "of the mix is tall enough to start above the layers the band merges."),
                           this->model_object()->name, merge_stats.whole_bands));
    if (merge_stats.reordered_top_bands > 0)
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
            Slic3r::format(L("Object %1%: on %2% merged layer bands of a mixed color sublayer the Bambu Studio colour order could not be "
                             "kept, so the top colour there may differ: the first sub-layer must reach above the layers the band merges."),
                           this->model_object()->name, merge_stats.reordered_top_bands));

    // Ultra (over-support walls): the per-layer "there is support under here" region the wall
    // classifier needs, built once here and dropped again below. When the feature is off this
    // leaves m_over_support_below empty, LayerRegion::make_perimeters hands the generator a null
    // pointer, and the generator takes its original code path verbatim - which is what makes the
    // off-mode G-code byte-identical.
    this->build_over_support_below();

    // EdgeSlicer, thin feature notice: each layer's own thread records into its regions; start from nothing.
    for (Layer *layer : m_layers)
        for (LayerRegion *layerm : layer->regions())
            layerm->thin_feature_layers.clear();

    BOOST_LOG_TRIVIAL(debug) << "Generating perimeters in parallel - start";
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0, m_layers.size()),
        [this](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
                m_print->throw_if_canceled();
                m_layers[layer_idx]->make_perimeters();
            }
        }
    );
    m_print->throw_if_canceled();
    this->clear_over_support_below();
    BOOST_LOG_TRIVIAL(debug) << "Generating perimeters in parallel - end";

    // EdgeSlicer, thin feature notice (design P3, D6 (a)): one notice per object, merged after the parallel loop.
    // Observation only; the notice names the object, so the slicing warning offers "Jump to [object]".
    {
        std::vector<const ThinFeatureLayer *> found;
        for (const Layer *layer : m_layers)
            for (const LayerRegion *layerm : layer->regions())
                for (const ThinFeatureLayer &thin : layerm->thin_feature_layers)
                    found.push_back(&thin);
        m_thin_feature_summary = summarize_thin_features(found);
        const std::string notice = thin_feature_notice(m_thin_feature_summary, this->model_object()->name);
        if (!notice.empty())
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, notice, PrintStateBase::SlicingThinFeatures);
    }

    det_dump_surfaces(*this, "2_make_perimeters_surfaces");
    det_dump_extrusions(*this, "2_make_perimeters_extrusions");
    this->set_done(posPerimeters);
}

std::vector<double> PrintObject::sparse_infill_layout_widths() const
{
    std::vector<double> widths(this->num_printing_regions(), 0.);
    for (size_t region_id = 0; region_id < widths.size(); ++ region_id) {
        const PrintRegion       &region = this->printing_region(region_id);
        const PrintRegionConfig &config = region.config();
        if (config.sparse_infill_density > 0 && (config.sparse_infill_pattern == ipLightning || is_octree_infill_pattern(config.sparse_infill_pattern)))
            widths[region_id] = region.sparse_infill_width(*this);
    }
    return widths;
}

void PrintObject::prepare_infill()
{
    // EdgeSlicer: the filament grouping of the last slice may have put a filament on a nozzle of another size since the octrees
    // and the lightning trees were built (it rewrites filament_map, and Print::apply() keeps that map). The infill lines
    // of a new pass take the new nozzle's width, so the trees have to be spaced for it as well.
    if (this->is_step_done(posPrepareInfill) && ! this->is_step_done(posInfill) &&
        m_sparse_infill_layout_widths != this->sparse_infill_layout_widths())
        this->invalidate_step_from_worker(posPrepareInfill);
    if (! this->set_started(posPrepareInfill))
        return;
    m_print->set_status(25, L("Generating infill regions"));
    if (m_typed_slices) {
        // To improve robustness of detect_surfaces_type() when reslicing (working with typed slices), see GH issue #7442.
        // The preceding step (perimeter generator) only modifies extra_perimeters and the extra perimeters are only used by discover_vertical_shells()
        // with more than a single region. If this step does not use Surface::extra_perimeters or Surface::extra_perimeters is always zero, it is safe
        // to reset to the untyped slices before re-runnning detect_surfaces_type().
        for (Layer* layer : m_layers) {
            layer->restore_untyped_slices_no_extra_perimeters();
            m_print->throw_if_canceled();
        }
        // The walls were made with the bed slabs' footprints handed over; the raw slices know nothing of that.
        this->apply_bed_slab_claims();
        // Orca #17382: the walls and the fill regions were generated with the anchors.
        anchor_bridges_in_neighbours(m_layers, [this]() { m_print->throw_if_canceled(); });
    }

    // This will assign a type (top/bottom/internal) to $layerm->slices.
    // Then the classifcation of $layerm->slices is transfered onto
    // the $layerm->fill_surfaces by clipping $layerm->fill_surfaces
    // by the cummulative area of the previous $layerm->fill_surfaces.
    this->detect_surfaces_type();
    m_print->throw_if_canceled();

    // Decide what surfaces are to be filled.
    // Here the stTop / stBottomBridge / stBottom infill is turned to just stInternal if zero top / bottom infill layers are configured.
    // Also tiny stInternal surfaces are turned to stInternalSolid.
    BOOST_LOG_TRIVIAL(info) << "Preparing fill surfaces..." << log_memory_info();
    for (auto *layer : m_layers)
        for (auto *region : layer->m_regions) {
            region->prepare_fill_surfaces();
            m_print->throw_if_canceled();
        }


    // Add solid fills to ensure the shell vertical thickness.
    this->discover_vertical_shells();
    m_print->throw_if_canceled();

    // Debugging output.
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
        for (const Layer *layer : m_layers) {
            LayerRegion *layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("3_discover_vertical_shells-final");
            layerm->export_region_fill_surfaces_to_svg_debug("3_discover_vertical_shells-final");
        } // for each layer
    } // for each region
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */


    // Detect, which fill surfaces are near external layers.
    // They will be split in internal and internal-solid surfaces.
    // The purpose is to add a configurable number of solid layers to support the TOP surfaces
    // and to add a configurable number of solid layers above the BOTTOM / BOTTOMBRIDGE surfaces
    // to close these surfaces reliably.
    //FIXME Vojtech: Is this a good place to add supporting infills below sloping perimeters?
    // Orca: Brought this function call before the process_external_surfaces, to allow bridges over holes to expand more than
    // one perimeter. Example of this is the bridge over the benchy lettering.
    this->discover_horizontal_shells();
    m_print->throw_if_canceled();

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
        for (const Layer *layer : m_layers) {
            LayerRegion *layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("5_discover_horizontal_shells-final");
            layerm->export_region_fill_surfaces_to_svg_debug("5_discover_horizontal_shells-final");
        } // for each layer
    } // for each region
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    // this will detect bridges and reverse bridges
    // and rearrange top/bottom/internal surfaces
    // It produces enlarged overlapping bridging areas.
    //
    // 1) stBottomBridge / stBottom infill is grown by 3mm and clipped by the total infill area. Bridges are detected. The areas may overlap.
    // 2) stTop is grown by 3mm and clipped by the grown bottom areas. The areas may overlap.
    // 3) Clip the internal surfaces by the grown top/bottom surfaces.
    // 4) Merge surfaces with the same style. This will mostly get rid of the overlaps.
    //FIXME This does not likely merge surfaces, which are supported by a material with different colors, but same properties.
    this->process_external_surfaces();
    m_print->throw_if_canceled();

    // Debugging output.
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
        for (const Layer *layer : m_layers) {
            LayerRegion *layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("7_process_external_surfaces-final");
            layerm->export_region_fill_surfaces_to_svg_debug("7_process_external_surfaces-final");
        } // for each layer
    } // for each region
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    // Only active if config->infill_only_where_needed. This step trims the sparse infill,
    // so it acts as an internal support. It maintains all other infill types intact.
    // Here the internal surfaces and perimeters have to be supported by the sparse infill.
    //FIXME The surfaces are supported by a sparse infill, but the sparse infill is only as large as the area to support.
    // Likely the sparse infill will not be anchored correctly, so it will not work as intended.
    // Also one wishes the perimeters to be supported by a full infill.
    this->clip_fill_surfaces();
    m_print->throw_if_canceled();

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
        for (const Layer *layer : m_layers) {
            LayerRegion *layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("8_clip_surfaces-final");
            layerm->export_region_fill_surfaces_to_svg_debug("8_clip_surfaces-final");
        } // for each layer
    } // for each region
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    // Orca: precompute the object's 3D connected bodies for separated infills / per-model
    // centering. Two islands belong to the same body when their slices overlap on adjacent
    // layers; islands that only overlap in top-down projection but never touch (e.g. interleaved
    // chain links) stay separate, matching "split to objects". Each layer island then records
    // the full bounding box of its body, so its infill is centered on that body as if it were
    // sliced alone. Compute this before bridges so anchors and extrusion share the same origin.
    // EdgeSlicer: #14674 ran this at the start of infill(); upstream moved it here in #15206, whose
    // bridge-anchor part we already carry, so the anchors use the same body origin.
    bool needs_separated_components = false;
    for (size_t i = 0; i < this->num_printing_regions(); ++ i) {
        const PrintRegionConfig &rc = this->printing_region(i).config();
        if (rc.separated_infills || rc.center_of_surface_pattern == CenterOfSurfacePattern::Each_Model ||
            (rc.sparse_infill_density.value > 0 && is_octree_infill_pattern(rc.sparse_infill_pattern.value))) {
            needs_separated_components = true;
            break;
        }
    }
    // Orca: Fast path: the feature only changes anything when the object is made of more than one
    // connected body. Detect that cheaply the same way as "Split to objects" - more than one
    // model part, or a single part whose mesh is splittable (is_splittable() is cached). A single
    // body already shares the object center, i.e. the default, so skip the connectivity pass.
    if (needs_separated_components) {
        int                parts      = 0;
        const ModelVolume *first_part = nullptr;
        for (const ModelVolume *v : this->model_object()->volumes)
            if (v->is_model_part()) { ++ parts; first_part = v; }
        if (parts <= 1 && ! (first_part != nullptr && first_part->is_splittable()))
            needs_separated_components = false;
    }
    m_separated_body_bboxes.clear();
    for (Layer *layer : m_layers)
        layer->lslices_separated_component_ids.clear();
    if (needs_separated_components) {
        const size_t        nl = m_layers.size();
        std::vector<size_t> offset(nl + 1, 0); // Orca: flat index of the first island of each layer
        for (size_t i = 0; i < nl; ++ i)
            offset[i + 1] = offset[i] + m_layers[i]->lslices.size();
        const size_t nreg = offset[nl];
        // Orca: Union-find over every (layer, island).
        std::vector<size_t> parent(nreg);
        for (size_t i = 0; i < nreg; ++ i) parent[i] = i;
        auto find = [&parent](size_t x) {
            while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; }
            return x;
        };
        auto unite = [&](size_t a, size_t b) { a = find(a); b = find(b); if (a != b) parent[a] = b; };
        // Orca: Join islands that overlap between two consecutive layers. Already-connected islands
        // cannot change the partition and need no polygon intersection.
        for (size_t i = 0; i + 1 < nl; ++ i) {
            m_print->throw_if_canceled();
            const Layer *la = m_layers[i], *lb = m_layers[i + 1];
            for (size_t a = 0; a < la->lslices.size(); ++ a)
                for (size_t b = 0; b < lb->lslices.size(); ++ b)
                    if (la->lslices_bboxes[a].overlap(lb->lslices_bboxes[b]) &&
                        find(offset[i] + a) != find(offset[i + 1] + b) &&
                        ! intersection_ex(la->lslices[a], lb->lslices[b]).empty())
                        unite(offset[i] + a, offset[i + 1] + b);
        }
        // Orca: Number the bodies by their first island and merge the bounding boxes of their islands.
        std::vector<size_t> body_of_root(nreg, size_t(-1));
        for (size_t i = 0; i < nl; ++ i) {
            Layer *layer = m_layers[i];
            layer->lslices_separated_component_ids.resize(layer->lslices.size());
            for (size_t a = 0; a < layer->lslices.size(); ++ a) {
                size_t &body = body_of_root[find(offset[i] + a)];
                if (body == size_t(-1)) {
                    body = m_separated_body_bboxes.size();
                    m_separated_body_bboxes.emplace_back();
                }
                m_separated_body_bboxes[body].merge(layer->lslices_bboxes[a]);
                layer->lslices_separated_component_ids[a] = body;
            }
        }
    }

    // Edge (consistent layer time PR 10): the bridge anchors below read the sparse infill through group_fills(). Drop the
    // choice of the slice before, so a re-slice anchors as a fresh one does; infill() chooses again.
    for (Layer *layer : m_layers) {
        layer->clt_infill_lines   = 0;
        layer->clt_infill_density = 0.f;
        layer->clt_infill_pred    = -1.f;
    }

    // Resin wells: a floor is solid whatever the shell and fill settings say.
    this->solidify_resin_well_floors();

    // Bridge anchoring already generates sparse lines. Both passes must see the same density.
    this->prepare_under_top_infill();
    // So does the band behind light walls, which is cut out of the sparse infill in group_fills().
    this->prepare_light_wall_bands();

    // the following step needs to be done before combination because it may need
    // to remove only half of the combined infill
    this->bridge_over_infill();
    m_print->throw_if_canceled();

    // Mixed nozzle diameters (BambuStudio v02.09.01.70 PrintObject.cpp:1042-1044): move the fill of every merge
    // span onto its group-top layer before the regular "infill every N layers" combination, which then leaves
    // the merged regions alone.
    this->combine_adaptive_infill();
    m_print->throw_if_canceled();

    // combine fill surfaces to honor the "infill every N layers" option
    this->combine_infill();
    m_print->throw_if_canceled();

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
        for (const Layer *layer : m_layers) {
            LayerRegion *layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("9_prepare_infill-final");
            layerm->export_region_fill_surfaces_to_svg_debug("9_prepare_infill-final");
        } // for each layer
    } // for each region
    for (const Layer *layer : m_layers) {
        layer->export_region_slices_to_svg_debug("9_prepare_infill-final");
        layer->export_region_fill_surfaces_to_svg_debug("9_prepare_infill-final");
    } // for each layer
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    // Mixed first slab: a bed slab is the object's first layer printed thicker, so it fills like layer 0 - all of it the
    // bottom surface (pattern, flow and speed), not the internal solid or sparse infill its top layer would type it as.
    for (Layer *layer : m_layers)
        for (LayerRegion *layerm : layer->m_regions)
            if (layerm->bed_slab())
                for (Surface &surface : layerm->fill_surfaces.surfaces)
                    if (surface.surface_type != stInternalVoid)
                        surface.surface_type = stBottom;

    det_dump_surfaces(*this, "3_prepare_infill_surfaces");
    m_sparse_infill_layout_widths = this->sparse_infill_layout_widths();
    this->set_done(posPrepareInfill);
}

void PrintObject::infill()
{
    // prerequisites
    this->prepare_infill();

    if (this->set_started(posInfill)) {
        m_print->set_status(35, L("Generating infill toolpath"));
        BOOST_LOG_TRIVIAL(debug) << "Filling layers in parallel - start";
        // Edge (consistent layer time PR 10): every layer is filled with its region's own infill first; the plan below
        // reads those fills.
        for (Layer *layer : m_layers) {
            layer->clt_infill_lines   = 0;
            layer->clt_infill_density = 0.f;
            layer->clt_infill_pred    = -1.f;
        }
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0, m_layers.size()),
            [this](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
                    m_print->throw_if_canceled();
                    m_layers[layer_idx]->make_fills(&m_adaptive_fill_octrees, this->m_lightning_generator.get());
                }
            }
        );
        m_print->throw_if_canceled();
        // Edge (consistent layer time PR 10, path 1): short layers get more sparse infill (lines, then density), predicted
        // from the fills just made; those layers are filled again with their choice.
        // The new fills are predicted again and a layer over the aim steps down (up to three more fills).
        ConsistentLayerTimeInfillState clt_state;
        std::vector<size_t>            refill = consistent_layer_time_infill_apply(*this, &clt_state);
        for (int pass = 0; !refill.empty() && pass < 4; ++pass) {
            tbb::parallel_for(tbb::blocked_range<size_t>(0, refill.size()), [this, &refill](const tbb::blocked_range<size_t> &range) {
                for (size_t i = range.begin(); i < range.end(); ++i) {
                    m_print->throw_if_canceled();
                    m_layers[refill[i]]->make_fills(&m_adaptive_fill_octrees, this->m_lightning_generator.get());
                }
            });
            m_print->throw_if_canceled();
            if (pass < 3)
                refill = consistent_layer_time_infill_verify(*this, clt_state, refill);
            else
                refill.clear();
        }
        BOOST_LOG_TRIVIAL(debug) << "Filling layers in parallel - end";
        /*  we could free memory now, but this would make this step not idempotent
        ### $_->fill_surfaces->clear for map @{$_->regions}, @{$object->layers};
        */
        det_dump_extrusions(*this, "4_infill_extrusions");
        this->warn_if_first_layer_prints_nothing(*this);
        this->set_done(posInfill);
    }
}

std::optional<double> PrintObject::floating_gap() const
{
    if (m_layers.empty() || m_model_object == nullptr || m_model_object->instances.empty() || !m_layers.front()->lslices.empty())
        return std::nullopt;
    // A sliver of an object resting on the bed can leave the first layer empty too; that is not floating.
    if (this->model_min_max_z().first < AUTO_DROP_FLOATING_Z)
        return std::nullopt;
    for (const Layer *layer : m_layers)
        if (!layer->lslices.empty())
            return layer->bottom_z();
    return std::nullopt;
}

// An object whose bed contact is narrower than the first-layer wall gets no first-layer extrusion
// at all: it starts in mid-air, and because getObjectExtruderMap (Print.cpp) finds no first-layer
// extruder for it, it gets no brim of any kind either (brim types and painted ears alike). Nothing
// here changes the slice; it only says so, with the width needed and the settings that fix it.
void PrintObject::warn_if_first_layer_prints_nothing(const PrintObject &layers_src)
{
    if (layers_src.layers().empty() || this->has_raft())
        return;
    const Layer *first = layers_src.layers().front();
    if (first->lslices.empty() || first->has_extrusions())
        return;
    // Mixed first slab: the first layer is empty on purpose, its bed contact prints on the slab's top layer, which reaches
    // down to the bed (the same test as GCode's empty first layer check). Owner hand test 2026-12-03: the warning named a
    // 14 mm contact "too narrow" for a 0.82 mm wall.
    if (layers_src.bed_slab_allowed() &&
        std::any_of(first->regions().begin(), first->regions().end(), [](const LayerRegion *layerm) {
            return std::any_of(layerm->adaptive_merge_patches.begin(), layerm->adaptive_merge_patches.end(),
                               [](const AdaptiveMergePatch &patch) { return patch.bottom_idx == 0 && ! patch.area().empty(); });
        }))
        return;

    // Contact width: the narrowest inward offset that erases the whole first-layer footprint.
    BoundingBox bbox = get_extents(first->lslices);
    double lo = 0., hi = unscaled(std::max(bbox.size().x(), bbox.size().y()));
    for (int i = 0; i < 24 && hi - lo > 0.002; ++ i) {
        const double mid = 0.5 * (lo + hi);
        if (offset_ex(first->lslices, -float(scale_(mid / 2.))).empty())
            hi = mid;
        else
            lo = mid;
    }
    const double contact = hi;

    // Wall settings of the first region that has first-layer slices.
    const LayerRegion *layerm = nullptr;
    for (const LayerRegion *r : first->regions())
        if (!r->slices.empty()) { layerm = r; break; }
    if (layerm == nullptr && !first->regions().empty())
        layerm = first->regions().front();
    if (layerm == nullptr)
        return;
    const Flow   ext_flow   = layerm->flow(frExternalPerimeter);
    const double line_width = ext_flow.width();
    const double nozzle     = ext_flow.nozzle_diameter();
    const bool   classic    = this->config().wall_generator.value == PerimeterGeneratorType::Classic;
    const bool   thin_walls = FineDetail::classic_thin_walls(layerm->region().config());

    auto mm = [](double v) { return Slic3r::format("%.2f", v); };
    std::string message;
    if (classic && !thin_walls) {
        // Classic walls without thin-wall detection need room for one whole external wall.
        // The wall vanishes a little before the contact is as narrow as the wall (the inward offset
        // of a curved band that thin collapses), hence "comfortably wider" and the 0.03 mm margin.
        message = Slic3r::format(_u8L("%1% prints nothing on the first layer: its bed contact (about %2% mm wide) is too narrow for the first-layer "
                                      "wall line width (%3% mm), so it gets no brim and starts in mid-air. With the current settings the bed "
                                      "contact must be comfortably wider than %3% mm."),
                                 this->model_object()->name, mm(contact), mm(line_width));
        const double suggest = std::floor((contact - 0.03) * 100.) / 100.;
        if (suggest >= 0.6 * nozzle)
            message += " " + Slic3r::format(_u8L("To fix it, set Wall generator to Arachne, turn on Detect thin wall, or set the first-layer line width to %1% mm or less."),
                                            mm(suggest));
        else
            message += " " + _u8L("To fix it, set Wall generator to Arachne or turn on Detect thin wall, or give the part a wider base.");
    } else {
        message = Slic3r::format(_u8L("%1% prints nothing on the first layer: its bed contact (about %2% mm wide) is too narrow to print, "
                                      "so it gets no brim and starts in mid-air. Give the part a wider base or reorient it."),
                                 this->model_object()->name, mm(contact));
    }
    this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, message, PrintStateBase::SlicingEmptyFirstLayer);
}

void PrintObject::ironing()
{
    if (this->set_started(posIroning)) {
        BOOST_LOG_TRIVIAL(debug) << "Ironing in parallel - start";
        tbb::parallel_for(
            // Ironing starting with layer 0 to support ironing all surfaces.
            tbb::blocked_range<size_t>(0, m_layers.size()),
            [this](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
                    m_print->throw_if_canceled();
                    m_layers[layer_idx]->make_ironing();
                }
            }
        );
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Ironing in parallel - end";
        this->set_done(posIroning);
    }
}

// ZAA (Z contouring). Whether this object wants the posContouring step at all, and whether any of
// the guards forbid it. The guards are documented in
// docs/superpowers/specs/2026-09-07-z-contouring-port.md.
bool PrintObject::need_z_contouring() const
{
    // Resin wells win: their walls and floors stay in the layer.
    if (m_resin_wells.made > 0)
        return false;
    // So do painted insets: the pocket is not in the mesh the contour follows.
    if (this->has_painted_insets())
        return false;

    size_t num_regions = this->num_printing_regions();
    bool   any_enabled = false;
    for (size_t region_id = 0; region_id < num_regions; region_id++)
        if (this->printing_region(region_id).config().zaa_enabled) {
            any_enabled = true;
            break;
        }
    if (!any_enabled)
        return false;

    // Guard (4a), spiral vase: the vase mode already owns Z along the whole path.
    if (m_print->config().spiral_mode.value) {
        BOOST_LOG_TRIVIAL(info) << "ZAA: skipped, spiral vase mode is on";
        return false;
    }

    // Guard (3), the fork's local-Z / painted-zone dithering planner (LocalZInterval, SubLayerPlan)
    // already subdivides the layer's Z budget in painted zones. Two independent things must not
    // claim the same budget, so ZAA yields to the planner for the whole object.
    if (m_print->config().dithering_local_z_mode.value) {
        BOOST_LOG_TRIVIAL(info) << "ZAA: skipped, local-Z dithering owns the layer Z budget";
        return false;
    }
    if (!this->local_z_intervals().empty()) {
        BOOST_LOG_TRIVIAL(info) << "ZAA: skipped, this object has a sub-layer plan";
        return false;
    }

    // Guard (4b), variable / adaptive layer height: ZAA re-purposes the intra-layer height budget,
    // and a per-layer height profile already varies it. Same exclusion offset_layers documents.
    if (m_model_object != nullptr && !m_model_object->layer_height_profile.empty()) {
        BOOST_LOG_TRIVIAL(info) << "ZAA: skipped, object has a variable layer height profile";
        return false;
    }

    // A PrintObject groups the instances that share their whole transformation but the XY
    // shift: an instance rotated, scaled or mirrored differently is a PrintObject of its own.
    // The first instance therefore stands for all of them (Orca #16461). Skip only when there
    // is no instance to raycast against.
    if (m_instances.empty()) {
        BOOST_LOG_TRIVIAL(info) << "ZAA: skipped, no instances";
        return false;
    }

    return true;
}

void PrintObject::contour_z()
{
    if (!this->set_started(posContouring))
        return;

    // EdgeSlicer: curved tops share this step and its mesh (CurvedTops.cpp). With
    // curved_tops_enabled off (the default) this is exactly the ZAA-only step it was.
    const bool zaa         = this->need_z_contouring();
    const bool curved_tops = m_config.curved_tops_enabled.value && !m_instances.empty() && m_resin_wells.made == 0 && !this->has_painted_insets();
    if (!curved_tops && m_config.curved_tops_enabled.value)
        // Resin wells or painted insets turned them off: no guard was read, so none re-plans them.
        this->set_curved_tops_guard_inputs_used({});
    if (!zaa && !curved_tops) {
        this->set_done(posContouring);
        return;
    }

    m_print->set_status(40, zaa ? L("Z contouring") : L("Curved tops"));
    BOOST_LOG_TRIVIAL(debug) << "Contouring in parallel - start";

    TriangleMesh mesh = this->m_model_object->raw_mesh();

    // The first instance stands for all copies that share this PrintObject's transformation.
    const ModelInstance     *inst          = m_instances.front().model_instance;
    Point                    center_offset = this->center_offset();
    Geometry::Transformation trans         = inst->get_transformation();

    double z = this->model_min_max_z().first;
    trans.set_offset(Vec3d(-unscale<double>(center_offset.x()), -unscale<double>(center_offset.y()), 0));
    mesh.transform(trans.get_matrix());

    sla::IndexedMesh imesh(mesh);
    imesh.ground_level_offset(-z);

    if (zaa)
        tbb::parallel_for(
            // Contouring starts with the second layer to avoid a build plate collision.
            tbb::blocked_range<size_t>(1, m_layers.size()),
            [this, &imesh](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_idx = range.begin(); layer_idx < range.end(); layer_idx++) {
                    m_print->throw_if_canceled();
                    m_layers[layer_idx]->make_contour_z(imesh);
                }
            }
        );
    m_print->throw_if_canceled();

    if (curved_tops) {
        // A refusal leaves the object planar; every refusal and every block is reported to the user.
        // What the guards read is recorded, so Print::apply() regenerates the walls when it changes.
        this->set_curved_tops_guard_inputs_used(curved_tops_guard_inputs(*this));
        const bool             clipped_before = m_curved_tops_clipped;
        const CurvedTopsResult ct             = apply_curved_tops(*this, mesh, imesh);
        // Safety net (review finding g): this step running again over layers an earlier, unfinished run
        // already cut (a cancel), with a guard now refusing, would print a cut-down top with nothing on
        // it. Print::apply() regenerates the walls before that can happen; should it ever be reached
        // anyway, stop rather than slice it.
        if (!ct.applied && clipped_before)
            throw Slic3r::SlicingError(Slic3r::format(_u8L("Curved tops: the top layers of %1% were cut for a curved top that is now "
                                                           "refused. Slice again."),
                                                      this->model_object()->name),
                                       this->id().id);
        // P3: developer overrides. In force: their own warning, every slice. Carried by the project but
        // Developer mode off: ignored, and the curved-tops message says so.
        const CurvedTopsDevOverrides dev     = curved_tops_dev_overrides(m_config);
        std::string                  ignored = dev.ignored_note();
        // Out-of-range override values: clamped by curved_tops_dev_overrides(), said here.
        if (dev.active)
            for (const std::string &note : dev.clamp_notes)
                ignored += (ignored.empty() ? "" : "\n") + note;
        if (!ct.applied)
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                                          Slic3r::format(_u8L("Curved tops (experimental): %1% is printed with flat top layers because %2%"),
                                                         this->model_object()->name, ct.refusal) +
                                              (ignored.empty() ? std::string() : "\n" + ignored),
                                          PrintStateBase::SlicingCurvedTopsUnavailable);
        else {
            std::string msg = ct.summary;
            for (const std::string &note : ct.notes)
                msg += "\n" + note;
            if (!ignored.empty())
                msg += "\n" + ignored;
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, msg, PrintStateBase::SlicingCurvedTopsSummary);
        }
        if (dev.active)
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                                          Slic3r::format(_u8L("%1% (object %2%)"), dev.active_message(), this->model_object()->name),
                                          PrintStateBase::SlicingCurvedTopsDevOverrides);
    }
    m_print->throw_if_canceled();
    BOOST_LOG_TRIVIAL(debug) << "Contouring in parallel - end";

    this->set_done(posContouring);
}

// BBS
void PrintObject::clear_overhangs_for_lift()
{
    if (!m_shared_object) {
        for (Layer* l : m_layers)
            l->loverhangs.clear();
    }
}

static const float g_min_overhang_percent_for_lift = 0.3f;

void PrintObject::detect_overhangs_for_lift()
{
    if (this->set_started(posDetectOverhangsForLift)) {
        const double nozzle_diameter = m_print->config().nozzle_diameter.get_at(0);
        const coordf_t line_width = this->config().get_abs_value("line_width", nozzle_diameter);

        const float min_overlap = line_width * g_min_overhang_percent_for_lift;
        size_t num_layers = this->layer_count();
        size_t num_raft_layers = m_slicing_params.raft_layers();

        m_print->set_status(71, L("Detect overhangs for auto-lift"));

        this->clear_overhangs_for_lift();

        tbb::spin_mutex layer_storage_mutex;
        tbb::parallel_for(tbb::blocked_range<size_t>(num_raft_layers + 1, num_layers),
            [this, min_overlap, line_width](const tbb::blocked_range<size_t>& range)
            {
                for (size_t layer_id = range.begin(); layer_id < range.end(); ++layer_id) {
                    Layer& layer = *m_layers[layer_id];
                    Layer& lower_layer = *layer.lower_layer;

                    ExPolygons overhangs = diff_ex(layer.lslices, offset_ex(lower_layer.lslices, scale_(min_overlap)));
                    layer.loverhangs = std::move(offset2_ex(overhangs, -0.1f * scale_(line_width), 0.1f * scale_(line_width)));
                    layer.loverhangs_bbox = get_extents(layer.loverhangs);
                }
            });

        this->warn_no_top_layers();
        this->set_done(posDetectOverhangsForLift);
    }
}

void PrintObject::generate_support_material()
{
    if (this->set_started(posSupportMaterial)) {
        this->clear_support_layers();
        m_brim_fin_foot.clear();
        // Overhang fin walls (Support/FinWalls.hpp) are planned before the support generators, which read what
        // they hold as blockers (append_fin_wall_blockers). The plan is held only while this step runs, even when
        // it is canceled, so nothing outside it ever reads a stale one. Walls off: nothing is planned.
        // The support fins' plan is held the same way: planned once on first use (the walls' obstacles, the
        // displacement or the live fins) and shared by all three.
        struct FinWallPlanScope {
            std::shared_ptr<const fins::WallPlan>      &plan;
            std::shared_ptr<const fins::FinStepPlan>   &fins;
            bool                                       &open;
            ~FinWallPlanScope() { plan.reset(); fins.reset(); open = false; }
        } fin_wall_plan_scope{ m_fin_wall_plan, m_fin_step_plan, m_fin_step_open };
        m_fin_wall_plan.reset();
        m_fin_step_plan.reset();
        m_fin_step_open = true;
        if (this->fin_walls_active()) {
            m_print->set_status(50, L("Planning fin walls"));
            m_fin_wall_plan = fins::plan_fin_walls(*this, [this]() { this->throw_if_canceled(); });
        }

        // Fin walls that hold every overhang answer the "needs support" check themselves.
        const bool walls_hold_all = m_fin_wall_plan != nullptr && ! m_fin_wall_plan->walls.empty() && m_fin_wall_plan->report.bare_area < 1.;
        if(!has_support() && !m_print->get_no_check_flag() && !walls_hold_all) {
            // BBS: pop a warning if objects have significant amount of overhangs but support material is not enabled
            // Note: we also need to pop warning if support is disabled and only raft is enabled
            m_print->set_status(50, L("Checking support necessity"));
            typedef std::chrono::high_resolution_clock clock_;
            typedef std::chrono::duration<double, std::ratio<1> > second_;
            std::chrono::time_point<clock_> t0{ clock_::now() };

            SupportNecessaryType sntype = this->is_support_necessary();

            double duration{ std::chrono::duration_cast<second_>(clock_::now() - t0).count() };
            BOOST_LOG_TRIVIAL(info) << std::fixed << std::setprecision(0) << "is_support_necessary takes " << duration << " secs.";

            if (sntype != NoNeedSupp) {
                std::map<SupportNecessaryType, std::string> reasons = {
                    {SharpTail,L("floating regions")},
                    {Cantilever,L("floating cantilever")},
                    {LargeOverhang,L("large overhangs")} };
                std::string warning_message = Slic3r::format(L("It seems object %s has %s. Please re-orient the object or enable support generation."),
                    this->model_object()->name, reasons[sntype]);
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, warning_message, PrintStateBase::SlicingNeedSupportOn);
            }

#if 0
            // Printing without supports. Empty layer means some objects or object parts are levitating,
            // therefore they cannot be printed without supports.
            for (const Layer *layer : m_layers)
                if (layer->empty())
                    throw Slic3r::SlicingError("Levitating objects cannot be printed without supports.");
#endif
        }

        // Modifier support groups (PR 3): the generators say which labelled modifiers kept interface.
        m_support_group_modifiers_with_interface.clear();
        m_support_group_modifiers_checked = false;
        if ((this->has_support() && m_layers.size() > 1) || (this->has_raft() && !m_layers.empty())) {
            m_print->set_status(50, L("Generating support"));

            this->_generate_support_material();
            m_print->throw_if_canceled();

            // EdgeSlicer (#1431): support the generators printed inside the part itself. Checked on what the
            // generators made, before fins, fin walls, stabilizers and anchors, which may meet the part on purpose.
            // A warning only; the support is left as it is.
            if (! m_shared_object) {
                const auto t0 = std::chrono::steady_clock::now();
                const support_overlap::Report overlap = support_overlap::check(*this);
                BOOST_LOG_TRIVIAL(info) << "Support overlap check: " << overlap.layers << " layer(s), took "
                    << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() << " ms";
                if (! overlap.empty())
                    this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                        support_overlap::warning_text(overlap, this->model_object()->name),
                        PrintStateBase::SlicingSupportOverlapsModel);
            }
        }
        // Orca: the tree support collision/avoidance caches and support nodes are only used while this step runs
        // (detect_overhangs() rebuilds them from scratch), so don't keep them resident until the next slice.
        // Side stabilizers below do not read this cache.
        this->clear_tree_support_preview_cache();

        // Support fins win the space (owner, 2026-11-27): the normal and tree support made above is cut back
        // from the fins' footprint by the fin gap, before the stabilizers, which keep out of the support.
        // Fins off: nothing is touched.
        // The overhang fin walls win their space the same way (walls off: the fins-only path, unchanged).
        if ((this->has_fins() || this->fin_walls_active()) && !m_shared_object) {
            FinDisplaceReport dr;
            displace_supports_for_fins(*this, [this]() { this->throw_if_canceled(); }, &dr);
            // Tree branches the fin walls cut, leaving pieces with nothing under them (D13: the organic tree routes
            // around the walls; the other tree styles are cut and counted).
            if (dr.floating > 0)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: its fin walls cut through tree support branches, leaving %2% branch section(s) with "
                                        "nothing under them (the lowest at a height of %3% mm). Use organic tree supports, which route "
                                        "around the walls, or normal supports."),
                                   this->model_object()->name, dr.floating, std::round(dr.floating_z * 10.) / 10.),
                    PrintStateBase::SlicingFinWallsTreeCut);
        }

        // Side stabilizers (Support/Stabilizers.hpp) ride on whatever support layers exist - the
        // generator's above, or none: they do not depend on Enable supports. With supports off the
        // block above is skipped, so no support, interface or raft is made; the stabilizers insert
        // their own support layers at the object's layer heights, as they do between supports.
        if (this->has_stabilizers() && !m_shared_object) {
            m_print->set_status(50, L("Generating side stabilizers"));
            const stabilizers::PlanReport stab = generate_stabilizer_supports(*this, [this]() { this->throw_if_canceled(); });
            const bool ribs = m_config.stabilizer_column_shape.value == scsRib;
            const std::string &stab_name = this->model_object()->name;
            if (stab.ribs_refused_raft)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: rib stabilizers can't stand on a raft, so none were generated. "
                                        "Set the raft layers to 0, or choose another column shape."), stab_name),
                    PrintStateBase::SlicingRibsRefused);
            if (ribs && (stab.ribs > stab.ribs_standing || stab.ribs_lost > 0 || stab.rib_tines_skipped > 0))
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: %2% of its %3% stabilizer rib(s) do not stand on the build plate (no room beside the part, "
                                        "or other support prints there), and %4% rib tine(s) were left out (the part too far from the rib "
                                        "for a tine to bridge, or other support printing there)."),
                                   stab_name, (stab.ribs > stab.ribs_standing ? stab.ribs - stab.ribs_standing : 0) + stab.ribs_lost,
                                   stab.ribs, stab.rib_tines_skipped),
                    PrintStateBase::SlicingRibsLost);
            if (ribs && ! stab.unreachable.empty()) {
                const Vec3d &p = stab.unreachable.front();
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: %2% painted stabilizer point(s) cannot be reached by a rib standing on the build plate "
                                        "(the first at a height of %3% mm). Move the paint lower, onto a side of the part with room "
                                        "beside it, or choose another column shape."),
                                   stab_name, stab.unreachable.size(), std::round(p.z() * 10.) / 10.),
                    PrintStateBase::SlicingRibsPaintUnreachable);
            }
            if (ribs && m_print->config().print_sequence == PrintSequence::ByObject && stab.rib_beyond_footprint > EPSILON)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: its stabilizer ribs reach up to %2% mm beyond the object. Arrange and the print-by-object "
                                        "clearance do not see them, so leave that much more room around it."),
                                   stab_name, std::round(stab.rib_beyond_footprint * 10.) / 10.),
                    PrintStateBase::SlicingRibsByObjectFootprint);
            // Painted stabilizer points are an explicit ask: say so when one cannot be honoured.
            if (! ribs && ! stab.unreachable.empty()) {
                const Vec3d &p = stab.unreachable.front();
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: %2% painted stabilizer point(s) cannot be reached by a printable strut (the first at a height of %3% mm). "
                                        "Move the paint higher, away from the bed or out of recesses, or give the struts more room."),
                                   this->model_object()->name, stab.unreachable.size(), std::round(p.z() * 10.) / 10.),
                    PrintStateBase::SlicingStabilizerPaintUnreachable);
            }
            // Manual stabilizers with nothing painted (stab.manual_without_paint) is a normal state, not worth a
            // warning (owner 2026-11-30: noise); SlicingStabilizerManualUnpainted stays reserved, never raised.
        }
        // Support fins (Support/Fins.hpp): after the supports (already cut back from them) and the
        // stabilizers, which they keep out of.
        if (this->has_fins() && !m_shared_object) {
            m_print->set_status(50, L("Generating support fins"));
            const fins::FinReport fr = generate_fin_supports(*this, [this]() { this->throw_if_canceled(); });
            const std::string &name = this->model_object()->name;
            if (fr.refused_raft)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: support fins can't stand on a raft, so none were generated. "
                                        "Set the raft layers to 0, or turn the fins off."), name),
                    PrintStateBase::SlicingFinsRefused);
            if (! fr.unreachable.empty()) {
                const Vec3d &p = fr.unreachable.front();
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: %2% painted fin spot(s) cannot get a fin standing on the build plate beside them "
                                        "(the first at a height of %3% mm). Paint them on a side of the part, lower down, or with more "
                                        "room around them."),
                                   name, fr.unreachable.size(), std::round(p.z() * 10.) / 10.),
                    PrintStateBase::SlicingFinsPaintUnreachable);
            }
            if (fr.fins_lost > 0 || fr.tines_lost > 0)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: its side stabilizers print where its support fins would stand, so %2% fin(s) and %3% tine(s) "
                                        "were left out (fins never print over a stabilizer, and tines stay on the part's own layers). "
                                        "Move the stabilizers away from the fins, or turn one of them off."),
                                   name, fr.fins_lost, fr.tines_lost),
                    PrintStateBase::SlicingFinsTinesSkipped);
            if (m_print->config().print_sequence == PrintSequence::ByObject && fr.beyond_footprint > EPSILON)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: its support fins reach up to %2% mm beyond the object. Arrange and the print-by-object "
                                        "clearance do not see them, so leave that much more room around it."),
                                   name, std::round(fr.beyond_footprint * 10.) / 10.),
                    PrintStateBase::SlicingFinsByObjectFootprint);
        }
        // Overhang fin walls (Support/FinWalls.hpp): after the edge fins and the stabilizers, which they keep out of.
        if (this->has_fin_walls() && !m_shared_object) {
            m_print->set_status(50, L("Generating fin walls"));
            const fins::WallReport wr = generate_fin_wall_supports(*this, [this]() { this->throw_if_canceled(); });
            const std::string &name = this->model_object()->name;
            if (wr.refused_raft)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: fin walls can't stand on a raft, so none were generated. "
                                        "Set the raft layers to 0, or turn the fin walls off."), name),
                    PrintStateBase::SlicingFinsRefused);
            // With supports off, what no wall holds prints over air. Full stands walls on the part too, so what it leaves
            // is out of reach (or a small hole).
            if (! wr.refused_raft && ! this->has_support() && wr.bare_area >= 1. && m_config.support_fin_walls.value == sfwFull)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: fin walls (Full) could not reach %2% mm2 of its overhangs (the lowest at a height of "
                                        "%3% mm; holes and slots under 6 mm get none), and supports are off, so those print over air. "
                                        "Turn supports on to support the rest."),
                                   name, std::round(wr.bare_area), std::round(wr.bare_z * 10.) / 10.),
                    PrintStateBase::SlicingFinWallsBare);
            else if (! wr.refused_raft && ! this->has_support() && wr.bare_area >= 1.)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: fin walls standing on the build plate do not reach %2% mm2 of its overhangs (the lowest "
                                        "at a height of %3% mm), and supports are off, so those print over air. Turn supports on to "
                                        "support the rest."),
                                   name, std::round(wr.bare_area), std::round(wr.bare_z * 10.) / 10.),
                    PrintStateBase::SlicingFinWallsBare);
            if (wr.walls_lost > 0 || wr.tines_lost > 0)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: its side stabilizers or support fins print where its fin walls would stand, so %2% wall(s) "
                                        "and %3% tine(s) were left out, and the overhang above them gets no support. Move the stabilizers or "
                                        "fins away from the walls, or turn one of them off."),
                                   name, wr.walls_lost, wr.tines_lost),
                    PrintStateBase::SlicingFinWallsLost);
            if (! wr.painted_unreachable.empty()) {
                const Vec3d &p = wr.painted_unreachable.front();
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: %2% fin spot(s) painted under an overhang cannot get a fin wall standing on the build "
                                        "plate under them (the first at a height of %3% mm). Paint them where the bed is below, or turn "
                                        "supports on."),
                                   name, wr.painted_unreachable.size(), std::round(p.z() * 10.) / 10.),
                    PrintStateBase::SlicingFinWallsPaintUnreachable);
            }
            if (m_print->config().print_sequence == PrintSequence::ByObject && wr.beyond_footprint > EPSILON)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: its fin walls reach up to %2% mm beyond the object. Arrange and the print-by-object "
                                        "clearance do not see them, so leave that much more room around it."),
                                   name, std::round(wr.beyond_footprint * 10.) / 10.),
                    PrintStateBase::SlicingFinsByObjectFootprint);
        }
        // Brim fins (Support/BrimFins.hpp, tests/design_brim_upgrades.md section 2): wedges at the first layer's corners.
        // After the supports and the other add-ons, which they keep out of (D12); before the anchors, which keep out of
        // them. Off: the mode is the only brim fin key read.
        if (this->has_brim_fins() && !m_shared_object) {
            m_print->set_status(50, L("Generating brim fins"));
            brimfins::BrimFinReport br = generate_brim_fins(*this, [this]() { this->throw_if_canceled(); });
            m_brim_fin_foot = std::move(br.foot);
            const std::string &name = this->model_object()->name;
            if (br.refused_raft)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: brim fins can't stand on a raft, so none were generated. "
                                        "Set the raft layers to 0, or turn the brim fins off."), name),
                    PrintStateBase::SlicingBrimFinsRefused);
            if (br.fins_dropped > 0)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: %2% of its %3% brim fin(s) were left out, because other support, a support "
                                        "blocker or the part itself takes more than half of their foot."),
                                   name, br.fins_dropped, br.sites),
                    PrintStateBase::SlicingBrimFinsDropped);
            if (br.webs_skipped > 0)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: %2% brim fin web section(s) were left out, where the part draws away from "
                                        "its fin by more than a web bridges or other support is in the way, so those fins hold less."),
                                   name, br.webs_skipped),
                    PrintStateBase::SlicingBrimFinsWebsSkipped);
            // D6: v1 prints the fins in the support filament. A support filament of another type will not weld to the part.
            const int sup = m_config.support_filament.value;
            if (br.fins_standing > 0 && sup > 0 && this->num_printing_regions() > 0) {
                const ConfigOptionStrings &types = m_print->config().filament_type;
                const int                  wall  = this->printing_region(0).config().wall_filament.value;
                if (! types.values.empty() && wall > 0 && types.get_at(size_t(sup - 1)) != types.get_at(size_t(wall - 1)))
                    this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                        Slic3r::format(_u8L("Object %1%: its brim fins print in the support filament (%2%), which is not the part's "
                                            "material (%3%), so their webs may not weld to the part and hold. Set the support "
                                            "filament to Default or to the part's filament."),
                                       name, types.get_at(size_t(sup - 1)), types.get_at(size_t(wall - 1))),
                        PrintStateBase::SlicingBrimFinsFilament);
            }
            if (m_print->config().print_sequence == PrintSequence::ByObject && br.beyond_footprint > EPSILON)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("Object %1%: its brim fins reach up to %2% mm beyond the object. Arrange and the print-by-object "
                                        "clearance do not see them, so leave that much more room around it."),
                                   name, std::round(br.beyond_footprint * 10.) / 10.),
                    PrintStateBase::SlicingBrimFinsByObjectFootprint);
        }
        // Support anchors (Support/SupportAnchors.hpp, tests/design_support_anchor_tines.md SA-1): interface tines in the
        // top Z gap under the lowest points of a part the bed does not hold. After every other add-on, so they keep out
        // of all of them. The mode is read first: Off reads no other anchor key. A shared copy aliases its source's
        // support layers, which already carry the source's tines.
        if (m_config.support_anchors.value != samOff && this->has_support() && m_layers.size() > 1 && !m_shared_object) {
            m_print->set_status(50, L("Generating support anchors"));
            const anchors::AnchorReport ar = anchors::generate_support_anchors(*this, [this]() { this->throw_if_canceled(); });
            BOOST_LOG_TRIVIAL(info) << "Support anchors on " << this->model_object()->name << ": " << ar.tines << " tines at " << ar.sites << " sites, " << ar.dropped << " dropped";
        }
        // Ultra (support groups, plan 2026-09-02 3.7): both this feature and support filament
        // matching (Chameleon) write SupportLayer::interface_by_extruder, so running both would
        // make the result depend on which ran last. The group wins and Chameleon stands down for
        // the object (chameleon_assign_support_interfaces, Print.cpp) - say so where the user can
        // see it. This is the only place it CAN be said: that pass runs after every object step
        // has finished, and active_step_add_warning needs a started step.
        // Modifier support groups, D10: flush into support stands down for the same reason
        // (WipingExtrusions::is_support_overriddable, ToolOrdering.cpp), so say that too.
        if (this->has_support_group_interface_filament()) {
            const bool matching = this->config().support_filament_matching.value;
            const bool flush    = this->config().flush_into_support.value;
            if (matching && flush)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    _u8L("Support filament matching and flush into support are off for this object because one of its support groups picks its own interface filament."),
                    PrintStateBase::SlicingSupportGroupChameleonOff);
            else if (matching)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    _u8L("Support filament matching is off for this object because one of its support groups picks its own interface filament."),
                    PrintStateBase::SlicingSupportGroupChameleonOff);
            else if (flush)
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    _u8L("Flush into support is off for this object because one of its support groups picks its own interface filament."),
                    PrintStateBase::SlicingSupportGroupChameleonOff);
        }
        // Ultra (support groups, plan Stage 4b): a classic tree decides how many roof layers it
        // builds while it propagates influence areas (TreeSupport::draw_circles), object-wide - the
        // roof geometry exists before anything knows about groups. A group's interface pattern,
        // spacing, density and filament DO follow the group there; its interface layer COUNT
        // cannot. Say so, once, where the user can see it. Organic trees and normal supports
        // honour the count, so neither ever raises this.
        // The style resolution SupportParameters performs: a tree object is built by the CLASSIC
        // generator only when it explicitly asks for one of the three classic styles; anything
        // else - smsDefault, or a normal-support style that does not apply to a tree - resolves
        // to organic (SupportParameters.hpp, and TreeSupport::generate() branches on it).
        const auto tree_style = m_config.support_style.value;
        const bool classic_tree = is_tree(m_config.support_type.value) &&
            (tree_style == smsTreeSlim || tree_style == smsTreeStrong || tree_style == smsTreeHybrid);
        if (classic_tree && this->has_support_group_interface_layer_override())
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                _u8L("Interface layer count is object-wide for classic tree supports; use organic trees or normal supports for per-group interface layers."),
                PrintStateBase::SlicingSupportGroupTreeInterfaceLayers);
        // Ultra (support groups, Stage 5): the three notices the plan's Stage 5 list asks for.
        // All NON_CRITICAL, all raised here for the same reason as the two above.
        // 1. The soluble rule of 3.6. A zero top Z distance is not a per-part quantity - it sets
        //    SlicingParameters::zero_gap_interface_* (Slicing.cpp), the bottom surface classification and the
        //    organic-tree static - so the strictest group wins and the WHOLE object follows it.
        //    Groups asking for a larger gap do not get their own; say so.
        if (const std::string soluble_group = this->support_group_soluble_name(); ! soluble_group.empty())
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                Slic3r::format(_u8L("Group \"%1%\" asks for a soluble interface, so this whole object uses a 0 mm top Z distance."),
                               soluble_group),
                PrintStateBase::SlicingSupportGroupSoluble);
        // 2. R3.4. The interface flow width is computed from the nozzle of the filament that draws
        //    it (support_material_interface_flow, Flow.cpp), so a group whose interface filament
        //    sits on a different nozzle prints its interface at a different width than the object's
        //    - which may not tile with it at the claim seam. True of tree roofs as well: they go
        //    through the same per-group SupportParameters.
        if (const std::vector<unsigned int> other = this->support_group_interface_extruders_other_nozzle(); ! other.empty()) {
            std::string slots;
            for (unsigned int e : other)
                slots += (slots.empty() ? "" : ", ") + std::to_string(e + 1);
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                Slic3r::format(_u8L("A support group's interface filament (%1%) is on a different nozzle than this object's support interface, so its interface is extruded at a different width."),
                               slots),
                PrintStateBase::SlicingSupportGroupInterfaceNozzle);
        }
        // 3. An interface filament this printer does not have. The volume's slot is never clamped -
        //    the group resolver copies it raw - so it is used as it is all the way down; the user
        //    has to be the one to fix it.
        if (const std::vector<int> missing = this->support_group_unresolvable_interface_filaments(); ! missing.empty()) {
            std::string slots;
            for (int slot : missing)
                slots += (slots.empty() ? "" : ", ") + std::to_string(slot);
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                Slic3r::format(_u8L("A support group asks for interface filament %1%, which is not loaded on this printer."),
                               slots),
                PrintStateBase::SlicingSupportGroupInterfaceFilament);
        }
        // Modifier support groups (design section 5, PR 3).
        // 4. A labelled modifier whose group never got any interface - nothing supported inside it,
        //    supports off, or every piece of it was a sliver handed back (D5).
        if (const std::vector<std::string> idle = this->support_group_idle_modifier_names(); ! idle.empty()) {
            std::string names;
            for (const std::string &n : idle)
                names += (names.empty() ? "\"" : ", \"") + n + "\"";
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                Slic3r::format(_u8L("Modifier %1% covers no support interface, so its support group has no effect."), names),
                PrintStateBase::SlicingSupportGroupModifierIdle);
        }
        // 5. PR 5: only a 0 mm modifier gap on an object with a gap, on normal supports or an organic tree,
        //    is honoured under the modifier; any other gap a modifier group asks for stays the object's.
        if (const std::vector<std::string> gap = this->support_group_modifier_gap_names(); ! gap.empty()) {
            std::string names;
            for (const std::string &n : gap)
                names += (names.empty() ? "\"" : ", \"") + n + "\"";
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                Slic3r::format(_u8L("Only a 0 mm top Z distance on normal or organic supports can differ under a modifier; support group %1% uses the object's %2% mm."), names,
                               float_to_string_decimal_point(m_config.support_top_z_distance.value)),
                PrintStateBase::SlicingSupportGroupModifierGap);
        }
        // 6. A group's interface filament on a nozzle that cannot print this object's layer height. The
        //    multi-diameter support merge, which would otherwise re-plan such a roof, is off whenever groups
        //    are active, so nothing else catches it.
        if (const std::vector<int> slots = this->support_group_interface_filaments_layer_height(); ! slots.empty()) {
            std::string list;
            for (int slot : slots)
                list += (list.empty() ? "" : ", ") + std::to_string(slot);
            this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                Slic3r::format(_u8L("A support group's interface filament (%1%) is on a nozzle that cannot print this object's %2% mm layer height."),
                               list, float_to_string_decimal_point(m_config.layer_height.value)),
                PrintStateBase::SlicingSupportGroupInterfaceLayerHeight);
        }
        this->set_done(posSupportMaterial);
    }
}

void PrintObject::estimate_curled_extrusions()
{
    if (this->set_started(posEstimateCurledExtrusions)) {
        this->warn_painted_insets();
        this->warn_resin_wells();
        const auto &regions = this->print()->m_print_regions;
        // The rule this step always had: curled lines exist only when some region has overhang speed on
        // (its first value). Kept as it was so the G-code does not move.
        const bool overhang_speed = std::any_of(regions.begin(), regions.end(),
                                                [](const PrintRegion *region) { return region->config().enable_overhang_speed.values.front(); });
        // Only the slowdown for curled perimeters reads the curled lines. GCode::_extrude extrudes each region's
        // walls with that region's config applied, so it reads that region's slowdown value for whichever filament
        // prints. The estimate may therefore be skipped only when NO region has it on in ANY flow-variant column;
        // a per-object override that turns it off for one object must not skip it while another region (or
        // the print default) has it on, or that object's neighbours would lose lines they read on main.
        const bool slowdown_read = std::any_of(regions.begin(), regions.end(), [](const PrintRegion *region) {
            return any_enabled(region->config().slowdown_for_curled_perimeters);
        });
        if (overhang_speed && slowdown_read) {

            // Estimate curling of support material and add it to the malformaition lines of each layer
            float support_flow_width = support_material_flow(this, this->config().layer_height).width();
            SupportSpotsGenerator::Params params{this->print()->m_config.filament_type.values,
                                                 float(this->print()->default_object_config().inner_wall_acceleration.values.front()),
                                                 this->config().raft_layers.getInt(), this->config().brim_type.value,
                                                 float(this->config().brim_width.getFloat())};
            SupportSpotsGenerator::estimate_malformations(this->layers(), params);
            m_print->throw_if_canceled();
        } else {
            for (Layer *layer : m_layers)
                layer->curled_lines.clear();
        }
        //this->set_done(posEstimateCurledExtrusions);
    }
}

void PrintObject::simplify_extrusion_path()
{
    if (this->set_started(posSimplifyPath)) {
        m_print->set_status(75, L("Optimizing toolpath"));
        BOOST_LOG_TRIVIAL(debug) << "Simplify extrusion path of object in parallel - start";
        //BBS: infill and walls
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0, m_layers.size()),
            [this](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
                    m_print->throw_if_canceled();
                    m_layers[layer_idx]->simplify_wall_extrusion_path();
                }
            }
        );
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Simplify wall extrusion path of object in parallel - end";
        this->set_done(posSimplifyPath);
    }

    if (this->set_started(posSimplifyInfill)) {
        m_print->set_status(75, L("Optimizing toolpath"));
        BOOST_LOG_TRIVIAL(debug) << "Simplify infill extrusion path of object in parallel - start";
        //BBS: infills
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0, m_layers.size()),
            [this](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                    m_print->throw_if_canceled();
                    m_layers[layer_idx]->simplify_infill_extrusion_path();
                }
            }
        );
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Simplify infill extrusion path of object in parallel - end";
        this->set_done(posSimplifyInfill);
    }

    if (this->set_started(posSimplifySupportPath)) {
        m_print->set_status(75, L("Optimizing toolpath"));
        BOOST_LOG_TRIVIAL(debug) << "Simplify extrusion path of support in parallel - start";
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0, m_support_layers.size()),
            [this](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
                    m_print->throw_if_canceled();
                    m_support_layers[layer_idx]->simplify_support_extrusion_path();
                }
            }
        );
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Simplify extrusion path of support in parallel - end";
        this->set_done(posSimplifySupportPath);
    }
}

// Orca: Separated body of the island containing a point of a layer, else of the island outline nearest within 1 mm, or -1.
static int separated_body_at(const Layer &layer, const Point &point)
{
    int    body = -1;
    double best = scaled<double>(1.);
    for (size_t i = 0; i < layer.lslices.size() && i < layer.lslices_separated_component_ids.size() && best > 0.; ++ i) {
        BoundingBox bbox = layer.lslices_bboxes[i];
        bbox.offset(coord_t(best));
        if (! bbox.contains(point))
            continue;
        const double dist = layer.lslices[i].contains(point) ? 0. : (layer.lslices[i].point_projection(point) - point).cast<double>().norm();
        if (dist < best) {
            best = dist;
            body = int(layer.lslices_separated_component_ids[i]);
        }
    }
    return body;
}

// Orca: The object mesh in the octree frame split by separated body. Each connected component goes to the body
// most of its sampled triangles lie on, sampled a layer height inside the solid at the layer nearest to them.
// EdgeSlicer: the mesh stands on the raft, as the printed layers do; slice_z is measured from the bottom of the object.
static std::vector<indexed_triangle_set> split_mesh_by_body(const PrintObject &object, const indexed_triangle_set &mesh, size_t num_bodies)
{
    const Eigen::Matrix3d             to_object = FillAdaptive::transform_to_world().toRotationMatrix();
    const double                      inset     = object.config().layer_height.value;
    const double                      raft_z    = object.slicing_parameters().object_print_z_min;
    std::vector<indexed_triangle_set> bodies(num_bodies);
    for (const indexed_triangle_set &component : its_split(mesh)) {
        std::vector<size_t> votes(num_bodies, 0);
        const size_t        step = std::max<size_t>(1, component.indices.size() / 8);
        for (size_t i = 0; i < component.indices.size(); i += step) {
            const stl_triangle_vertex_indices &tri = component.indices[i];
            const Vec3d a = component.vertices[tri[0]].cast<double>(), b = component.vertices[tri[1]].cast<double>(),
                        d = component.vertices[tri[2]].cast<double>();
            const Vec3d  normal = (b - a).cross(d - a);
            const double area2  = normal.norm();
            Vec3d        c = to_object * ((a + b + d) / 3. - (area2 > 0. ? Vec3d(normal * (inset / area2)) : Vec3d::Zero()));
            c.z() -= raft_z;
            size_t lo = 0, hi = object.layer_count();
            while (lo < hi) {
                const size_t mid = (lo + hi) / 2;
                if (object.get_layer(int(mid))->slice_z < c.z())
                    lo = mid + 1;
                else
                    hi = mid;
            }
            if (lo == object.layer_count() || (lo > 0 && c.z() - object.get_layer(int(lo) - 1)->slice_z < object.get_layer(int(lo))->slice_z - c.z()))
                -- lo;
            if (const int body = separated_body_at(*object.get_layer(int(lo)), Point(scaled<coord_t>(c.x()), scaled<coord_t>(c.y()))); body >= 0)
                ++ votes[body];
        }
        if (const auto best = std::max_element(votes.begin(), votes.end()); *best > 0)
            its_merge(bodies[best - votes.begin()], component);
    }
    return bodies;
}

FillAdaptive::RegionOctrees PrintObject::prepare_adaptive_infill_data(
    const std::vector<std::pair<const Surface *, const Layer *>> &surfaces_w_layer) const
{
    using namespace FillAdaptive;

    // Orca: Each region fills with the octrees of its own line spacing, shared by the regions of equal spacing.
    const std::vector<double>            line_spacing = adaptive_fill_line_spacing(*this);
    std::vector<std::pair<double, bool>> spacings; // Line spacing, support cubic.
    RegionOctrees                        octrees;
    octrees.region_set.assign(line_spacing.size(), -1);
    for (size_t region_id = 0; region_id < line_spacing.size(); ++ region_id)
        if (line_spacing[region_id] > 0.) {
            const std::pair<double, bool> spacing(line_spacing[region_id], this->printing_region(region_id).config().sparse_infill_pattern == ipSupportCubic);
            const auto                    it = std::find(spacings.begin(), spacings.end(), spacing);
            octrees.region_set[region_id]    = int(it - spacings.begin());
            if (it == spacings.end())
                spacings.push_back(spacing);
        }
    if (spacings.empty() || this->layers().empty())
        return {};
    octrees.sets.resize(spacings.size());

    indexed_triangle_set mesh = this->model_object()->raw_indexed_triangle_set();
    // Rotate mesh and build octree on it with axis-aligned (standart base) cubes.
    auto to_octree = transform_to_octree().toRotationMatrix();
    // EdgeSlicer: lifted by the raft, as the bridging surfaces below and the layers that are filled (print_z) are.
    Transform3d to_print = this->trafo_centered();
    to_print.translation().z() += this->slicing_parameters().object_print_z_min;
    its_transform(mesh, to_octree * to_print, true);

    // Triangulate internal bridging surfaces.
    std::vector<std::vector<Vec3d>> overhangs(std::max(surfaces_w_layer.size(), size_t(1)));
    // ^ make sure vector is not empty, even with no briding surfaces we still want to build the adaptive trees later, some continue normally
    tbb::parallel_for(tbb::blocked_range<int>(0, surfaces_w_layer.size()),
        [this, &to_octree, &overhangs, &surfaces_w_layer](const tbb::blocked_range<int> &range) {
            PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
            for (int surface_idx = range.begin(); surface_idx < range.end(); ++surface_idx) {
                std::vector<Vec3d> &out = overhangs[surface_idx];
                m_print->throw_if_canceled();
                append(out, triangulate_expolygon_3d(surfaces_w_layer[surface_idx].first->expolygon,
                                                   float(surfaces_w_layer[surface_idx].second->bottom_z())));
                for (Vec3d &p : out)
                    p = (to_octree * p).eval();
            }
        });

    // Orca: Each body gets the octree it has when sliced on its own, from its own triangles, for each line spacing
    // its regions fill with. Body num_bodies stands for the whole object, which serves an object of a single body
    // and the surfaces of bodies that have no octree of their own.
    const size_t                           num_bodies = m_separated_body_bboxes.size();
    std::vector<std::pair<size_t, size_t>> to_build; // Set, body.
    std::vector<indexed_triangle_set>      body_meshes;
    std::vector<std::vector<Vec3d>>        body_overhangs(num_bodies);
    if (num_bodies > 1) {
        body_meshes = split_mesh_by_body(*this, mesh, num_bodies);
        for (size_t i = 0; i < surfaces_w_layer.size(); ++ i)
            if (const int body = separated_body_at(*surfaces_w_layer[i].second, surfaces_w_layer[i].first->expolygon.contour.points.front()); body >= 0)
                append(body_overhangs[body], overhangs[i]);
        std::vector<std::vector<char>> fills(spacings.size(), std::vector<char>(num_bodies + 1, false));
        for (const Layer *layer : m_layers)
            for (size_t region_id = 0; region_id < layer->regions().size() && region_id < octrees.region_set.size(); ++ region_id)
                if (const int set = octrees.region_set[region_id]; set >= 0)
                    for (const Surface &surface : layer->regions()[region_id]->fill_surfaces) {
                        const int body = separated_body_at(*layer, surface.expolygon.contour.points.front());
                        fills[set][body >= 0 && ! body_meshes[body].indices.empty() ? size_t(body) : num_bodies] = true;
                    }
        for (size_t set = 0; set < spacings.size(); ++ set) {
            octrees.sets[set].bodies.resize(num_bodies);
            for (size_t body = 0; body <= num_bodies; ++ body)
                if (fills[set][body])
                    to_build.emplace_back(set, body);
        }
    } else
        for (size_t set = 0; set < spacings.size(); ++ set)
            to_build.emplace_back(set, num_bodies);

    // and gather them.
    for (size_t i = 1; i < overhangs.size(); ++ i)
        append(overhangs.front(), std::move(overhangs[i]));

    tbb::parallel_for(tbb::blocked_range<size_t>(0, to_build.size()), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t i = range.begin(); i < range.end(); ++ i) {
            m_print->throw_if_canceled();
            const auto [set, body] = to_build[i];
            const bool object      = body == num_bodies;
            (object ? octrees.sets[set].object : octrees.sets[set].bodies[body]) =
                build_octree(object ? mesh : body_meshes[body], object ? overhangs.front() : body_overhangs[body], spacings[set].first,
                             spacings[set].second);
        }
    });
    return octrees;
}

FillLightning::GeneratorPtr PrintObject::prepare_lightning_infill_data()
{
    bool has_lightning_infill = false;
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id)
        if (const PrintRegionConfig& config = this->printing_region(region_id).config(); config.sparse_infill_density > 0 && config.sparse_infill_pattern == ipLightning) {
            has_lightning_infill = true;
            break;
        }

    return has_lightning_infill ? FillLightning::build_generator(std::as_const(*this), [this]() -> void { this->throw_if_canceled(); }) : FillLightning::GeneratorPtr();
}

AdaptiveInfillFields PrintObject::prepare_adaptive_infill_fields() const
{
    AdaptiveInfillFields fields;
    std::array<bool, size_t(AdaptiveInfillMode::Count)> modes{};
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id)
        if (const PrintRegionConfig &config = this->printing_region(region_id).config();
            config.sparse_infill_density > 0 && config.sparse_infill_density < 100 && is_adaptive_infill_pattern(config.sparse_infill_pattern))
            modes[size_t(config.adaptive_infill_mode.value)] = true;
    modes[size_t(AdaptiveInfillMode::Disabled)] = false;
    if (std::find(modes.begin(), modes.end(), true) == modes.end() || m_layers.empty())
        return fields;

    std::vector<AdaptiveInfillField::Slice> slices;
    slices.reserve(m_layers.size());
    BoundingBox bbox;
    for (const Layer *layer : m_layers) {
        slices.push_back({layer->bottom_z(), layer->print_z, &layer->lslices});
        bbox.merge(get_extents(layer->lslices));
    }
    if (!bbox.defined)
        return fields;
    for (size_t mode = 0; mode < modes.size(); ++mode) {
        if (!modes[mode])
            continue;
        // Without a field, the infill falls back to the regular pattern.
        auto field = std::make_unique<AdaptiveInfillField>(slices, bbox, AdaptiveInfillMode(mode), [this]() { m_print->throw_if_canceled(); });
        if (!field->empty())
            fields[mode] = std::move(field);
    }
    return fields;
}

void PrintObject::clear_layers()
{
    this->clear_local_z_plan();
    if (!m_shared_object) {
        for (Layer *l : m_layers)
            delete l;
        m_layers.clear();
    }
}

Layer* PrintObject::add_layer(int id, coordf_t height, coordf_t print_z, coordf_t slice_z)
{
    m_layers.emplace_back(new Layer(id, this, height, print_z, slice_z));
    return m_layers.back();
}

const SupportLayer* PrintObject::get_support_layer_at_printz(coordf_t print_z, coordf_t epsilon) const
{
    coordf_t limit = print_z - epsilon;
    auto it = Slic3r::lower_bound_by_predicate(m_support_layers.begin(), m_support_layers.end(), [limit](const SupportLayer* layer) { return layer->print_z < limit; });
    return (it == m_support_layers.end() || (*it)->print_z > print_z + epsilon) ? nullptr : *it;
}

SupportLayer* PrintObject::get_support_layer_at_printz(coordf_t print_z, coordf_t epsilon)
{
    return const_cast<SupportLayer*>(std::as_const(*this).get_support_layer_at_printz(print_z, epsilon));
}

void PrintObject::clear_support_layers()
{
    if (!m_shared_object) {
        for (SupportLayer* l : m_support_layers)
            delete l;
        m_support_layers.clear();
        for (auto l : m_layers) {
            l->sharp_tails.clear();
            l->sharp_tails_height.clear();
            l->cantilevers.clear();
            l->support_overhangs.clear();
        }
    }
}

void PrintObject::remember_first_layer_for_release()
{
    m_released_first_layer = ReleasedFirstLayer();
    if (layer_count() == 0 || m_instances.empty())
        return;
    // As get_first_layer_bbox() computes it from the layers (the brim bbox it may return instead is kept anyway).
    const Layer *layer = get_layer(0);
    // Orca #17885: all instances, by the same helper get_first_layer_bbox() uses.
    m_released_first_layer.bbox = first_layer_instances_bbox(*layer);
    // Summed exactly as there (float += double), so the area is the same to the last bit.
    float a = 0;
    for (const ExPolygon &slice : layer->lslices)
        a += area(slice);
    m_released_first_layer.area         = a;
    m_released_first_layer.layer_height = layer->height;
    m_released_first_layer.valid        = true;
}

void PrintObject::release_slice_data()
{
    // A sharing object was detached by clear_shared_object(), so these free only this object's own layers.
    this->clear_support_layers();
    this->clear_layers();
    this->invalidate_all_steps_without_cancel();
    m_slicing_params.valid = false;
}

std::shared_ptr<TreeSupportData> PrintObject::alloc_tree_support_preview_cache()
{
    if (!m_tree_support_preview_cache) {
        const coordf_t xy_distance = m_config.support_object_xy_distance.value;
        m_tree_support_preview_cache = std::make_shared<TreeSupportData>(*this, xy_distance, g_config_tree_support_collision_resolution);
    }

    return m_tree_support_preview_cache;
}

SupportLayer* PrintObject::add_tree_support_layer(int id, coordf_t height, coordf_t print_z, coordf_t slice_z)
{
    m_support_layers.emplace_back(new SupportLayer(id, 0, this, height, print_z, slice_z));
    m_support_layers.back()->support_type = stInnerTree;
    return m_support_layers.back();
}

SupportLayer* PrintObject::add_support_layer(int id, int interface_id, coordf_t height, coordf_t print_z)
{
    m_support_layers.emplace_back(new SupportLayer(id, interface_id, this, height, print_z, -1));
    return m_support_layers.back();
}

SupportLayerPtrs::iterator PrintObject::insert_support_layer(SupportLayerPtrs::iterator pos, size_t id, size_t interface_id, coordf_t height, coordf_t print_z, coordf_t slice_z)
{
    return m_support_layers.insert(pos, new SupportLayer(id, interface_id, this, height, print_z, slice_z));
}

SupportLayer* PrintObject::new_detached_support_layer(size_t id, size_t interface_id, coordf_t height, coordf_t print_z, coordf_t slice_z)
{
    return new SupportLayer(id, interface_id, this, height, print_z, slice_z);
}

void PrintObject::delete_detached_support_layer(SupportLayer *layer)
{
    delete layer;
}

// Called by Print::apply().
// This method only accepts PrintObjectConfig and PrintRegionConfig option keys.
bool PrintObject::invalidate_state_by_config_options(
    const ConfigOptionResolver &old_config, const ConfigOptionResolver &new_config, const std::vector<t_config_option_key> &opt_keys)
{
    if (opt_keys.empty())
        return false;

    std::vector<PrintObjectStep> steps;
    bool invalidated = false;
    // Edge (consistent layer time PR 10): with the extra infill of short layers set, the speeds and accelerations it
    // predicts the layer times from re-make the infill (consistent_layer_time_infill_apply()).
    if (consistent_layer_time_infill_requested(m_print->config(), nullptr) &&
        std::any_of(opt_keys.begin(), opt_keys.end(), [](const t_config_option_key &key) {
            return key.find("speed") != std::string::npos || key.find("acceleration") != std::string::npos ||
                   key == "small_perimeter_threshold";
        }))
        steps.emplace_back(posInfill);
    // Resin wells are cut into the slices, as wide as the walls around them.
    const bool resin_wells = [this]() {
        for (size_t i = 0; i < this->num_printing_regions(); ++i)
            if (this->printing_region(i).config().resin_well_mode.value != ResinWellMode::Off)
                return true;
        return false;
    }();
    // Painted insets are cut into the slices too, and keep a wall of two lines.
    const bool painted_insets = m_model_object->is_inset_painted();
    for (const t_config_option_key &opt_key : opt_keys) {
        if (opt_key == "inset_depth" || opt_key == "inset_depth_2" || opt_key == "inset_depth_3" || opt_key == "inset_depth_4" ||
            opt_key == "inset_edge_wall") {
            // Without paint they do nothing.
            if (painted_insets)
                steps.emplace_back(posSlice);
            continue;
        }
        if (painted_insets && (opt_key == "line_width" || opt_key == "outer_wall_line_width" || opt_key == "inner_wall_line_width" ||
                               opt_key == "nozzle_outer_wall_line_width" || opt_key == "nozzle_inner_wall_line_width" ||
                               opt_key == "wall_filament" || opt_key == "outer_wall_filament" || opt_key == "zaa_enabled" || opt_key == "offset_layers" ||
                               opt_key == "curved_tops_enabled"))
            steps.emplace_back(posSlice);
        if (opt_key == "resin_well_mode" ||
            (resin_wells && (opt_key == "resin_rim_layers" || opt_key == "resin_rim_wall_loops" || opt_key == "wall_loops" ||
                             opt_key == "wall_generator" || opt_key == "wall_filament" || opt_key == "outer_wall_filament" ||
                             opt_key == "line_width" || opt_key == "outer_wall_line_width" || opt_key == "inner_wall_line_width" ||
                             opt_key == "nozzle_outer_wall_line_width" || opt_key == "nozzle_inner_wall_line_width")))
            steps.emplace_back(posSlice);
        if (   opt_key == "brim_width"
            || opt_key == "brim_object_gap"
            || opt_key == "brim_use_efc_outline"
            || opt_key == "brim_type"
            || opt_key == "brim_ears_max_angle"
            || opt_key == "brim_ears_detection_length"
            || opt_key == "brim_ears_outer_only"
            // BBS: brim generation depends on printing speed
            || opt_key == "outer_wall_speed"
            || opt_key == "small_perimeter_speed"
            || opt_key == "small_perimeter_threshold"
            || opt_key == "small_support_perimeter_speed"
            || opt_key == "small_support_perimeter_threshold"
            || opt_key == "sparse_infill_speed"
            || opt_key == "inner_wall_speed"
            || opt_key == "support_speed"
            || opt_key == "internal_solid_infill_speed"
            || opt_key == "top_surface_speed") {
            // Brim is printed below supports, support invalidates brim and skirt.
            steps.emplace_back(posSupportMaterial);
            if (opt_key == "brim_type" || opt_key == "brim_width") {
                // Regenerate the walls when the brim starts or stops putting the first layer's outer walls first.
                auto outer_walls_first = [](const ConfigOptionResolver &config) {
                    return brim_puts_outer_walls_first(config.option<ConfigOptionEnum<BrimType>>("brim_type")->value,
                                                       config.option<ConfigOptionFloat>("brim_width")->value);
                };
                if (outer_walls_first(old_config) != outer_walls_first(new_config))
                    steps.emplace_back(posPerimeters);
            }
        } else if (
               opt_key == "wall_loops"
            || opt_key == "resin_well_mode"
            || opt_key == "resin_rim_layers"
            || opt_key == "resin_rim_wall_loops"
            || opt_key == "alternate_extra_wall"
            || opt_key == "top_one_wall_type"
            || opt_key == "min_width_top_surface"
            || opt_key == "only_one_wall_first_layer"
            || opt_key == "only_one_wall_bottom"
            || opt_key == "extra_perimeters_on_overhangs"
            || opt_key == "detect_overhang_wall"
            || opt_key == "initial_layer_line_width"
            || opt_key == "inner_wall_line_width"
            || opt_key == "infill_wall_overlap"
            || opt_key == "top_bottom_infill_wall_overlap"
            || opt_key == "seam_gap"
            || opt_key == "role_based_wipe_speed"
            || opt_key == "wipe_on_loops"
            || opt_key == "wipe_speed") {
            steps.emplace_back(posPerimeters);
        } else if (
            opt_key == "small_area_infill_flow_compensation_model") {
            steps.emplace_back(posSlice);
        } else if (opt_key == "gap_infill_speed"
            || opt_key == "filter_out_gap_fill" ) {
            // Return true if gap-fill speed has changed from zero value to non-zero or from non-zero value to zero.
            auto is_gap_fill_changed_state_due_to_speed = [&opt_key, &old_config, &new_config]() -> bool {
                if (opt_key == "gap_infill_speed") {
                    const auto *old_gap_fill_speed = old_config.option<ConfigOptionFloat>(opt_key);
                    const auto *new_gap_fill_speed = new_config.option<ConfigOptionFloat>(opt_key);
                    assert(old_gap_fill_speed && new_gap_fill_speed);
                    return (old_gap_fill_speed->value > 0.f && new_gap_fill_speed->value == 0.f) ||
                           (old_gap_fill_speed->value == 0.f && new_gap_fill_speed->value > 0.f);
                }
                return false;
            };

            // Filtering of unprintable regions in multi-material segmentation depends on if gap-fill is enabled or not.
            // So step posSlice is invalidated when gap-fill was enabled/disabled by option "filter_out_gap_fill" or by
            // changing "gap_infill_speed" to force recomputation of the multi-material segmentation.
            if (this->is_mm_painted() && (opt_key == "filter_out_gap_fill" && (opt_key == "gap_infill_speed" && is_gap_fill_changed_state_due_to_speed())))
                steps.emplace_back(posSlice);
            steps.emplace_back(posPerimeters);
        } else if (
               opt_key == "layer_height"
            || opt_key == "dithering_z_step_size"
            || opt_key == "dithering_local_z_mode"
            || opt_key == "enable_mixed_color_sublayer"
            || opt_key == "dithering_local_z_whole_objects"
            || opt_key == "dithering_local_z_direct_multicolor"
            || opt_key == "dithering_step_painted_zones_only"
            || opt_key == "mixed_filament_component_bias_enabled"
            || opt_key == "mixed_filament_region_collapse"
            || opt_key == "mmu_segmented_region_max_width"
            || opt_key == "mmu_segmented_region_interlocking_depth"
            || opt_key == "paint_depth_mode"
            || opt_key == "paint_depth_walls"
            || opt_key == "paint_depth_mm"
            || opt_key == "paint_infill_override"
            || opt_key == "paint_depth_solid_interfaces"
            // Vertical paint-depth alignment fix (.superpowers/sdd/2026-08-31-paint-depth/
            // vertical-depth-investigation.md section 4 "Invalidation"): segmentation_top_and_
            // bottom_layers (MultiMaterialSegmentation.cpp) now consults top_shell_thickness /
            // bottom_shell_thickness too (previously only discover_vertical_shells /
            // discover_horizontal_shells at posPrepareInfill did, where these two keys were
            // routed below). Moved here (posSlice cascades forward to posPrepareInfill and
            // everything after it - PrintObject::invalidate_step) so editing either re-runs
            // the MMU segmentation, not just the later shell-generation step.
            || opt_key == "top_shell_thickness"
            || opt_key == "bottom_shell_thickness"
            // Paint penetration: read by the same MMU segmentation top/bottom descent.
            || opt_key == "top_color_penetration_layers"
            || opt_key == "bottom_color_penetration_layers"
            || opt_key == "raft_layers"
            || opt_key == "raft_contact_distance"
            || opt_key == "slice_closing_radius"
            || opt_key == "slicing_mode"
            || opt_key == "slowdown_for_curled_perimeters"
            || opt_key == "make_overhang_printable"
            || opt_key == "make_overhang_printable_angle"
            || opt_key == "make_overhang_printable_hole_size"
            || opt_key == "interlocking_beam"
            || opt_key == "interlocking_orientation"
            || opt_key == "interlocking_beam_layer_count"
            || opt_key == "interlocking_depth"
            || opt_key == "interlocking_boundary_avoidance"
            || opt_key == "interlocking_beam_width") {
            steps.emplace_back(posSlice);
        } else if (
               opt_key == "mixed_filament_gradient_mode"
            || opt_key == "mixed_filament_height_lower_bound"
            || opt_key == "mixed_filament_height_upper_bound"
            || opt_key == "mixed_filament_advanced_dithering"
            || opt_key == "mixed_filament_component_bias_enabled"
            || opt_key == "mixed_filament_surface_indentation"
            || opt_key == "mixed_filament_region_collapse"
            || opt_key == "mixed_filament_definitions") {
            // Mixed filament gradient controls affect layer cadence and virtual
            // tool distribution, so force a re-slice prompt like other
            // layer-structure settings.
            steps.emplace_back(posSlice);
		} else if (
               opt_key == "elefant_foot_compensation"
            || opt_key == "elefant_foot_compensation_layers"
            || opt_key == "elefant_foot_layers_density"
            || opt_key == "support_top_z_distance"
            || opt_key == "support_bottom_z_distance"
            || opt_key == "xy_hole_compensation"
            || opt_key == "enable_circle_compensation"
            || opt_key == "circle_compensation_manual_offset"
            || opt_key == "xy_contour_compensation"
            //BBS: [Arthur] the following params affect bottomBridge surface type detection
            || opt_key == "support_type"
            || opt_key == "bridge_no_support"
            || opt_key == "max_bridge_length"
            || opt_key == "support_interface_top_layers"
            || opt_key == "support_critical_regions_only"
            // Ultra (over-support surfaces / walls): decides the bottom surface type and, since
            // the walls pass, the wall roles too - same as the keys above it in this group.
            || opt_key == "over_support_surfaces"
            || opt_key == "hole_to_polyhole"
            || opt_key == "hole_to_polyhole_threshold"
            || opt_key == "hole_to_polyhole_twisted"
            || opt_key == "hole_to_polyhole_max_edges"
            ) {
            steps.emplace_back(posSlice);
        } else if (opt_key == "image_fill_params" || opt_key == "image_fill_detail") {
            // Image Fill's annotation and the dialog's default facet size. Both are descriptive:
            // the slicer reads the painting in mmu_segmentation_facets, which invalidates on its
            // own, and never reads these. Nothing is invalidated here on purpose - without this
            // branch the legacy fallback at the end of the chain would invalidate every step for
            // an edit that cannot change a single extrusion.
        } else if (opt_key == "enable_support") {
            steps.emplace_back(posSupportMaterial);
            // Orca: with supports, Auto picks no waves for the bridges.
            for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
                const PrintRegionConfig &config = this->printing_region(region_id).config();
                if (config.bridge_pattern == ipAuto || config.cantilever_bridge_pattern == ipAuto)
                    steps.emplace_back(posInfill);
            }
            // Ultra (over-support surfaces / walls): the classifier reads has_support(), so turning
            // supports on or off changes bottom surface types AND wall roles. Re-slice for it, the
            // same way the soluble-interface case below already does.
            if (m_config.support_top_z_distance == 0. || this->any_region_over_support()) {
            	// Enabling / disabling supports while soluble support interface is enabled.
            	// This changes the bridging logic (bridging enabled without supports, disabled with supports).
            	// Reset everything.
            	// See GH #1482 for details.
	            steps.emplace_back(posSlice);
	        }
        } else if (
        	   opt_key == "support_type"
            || opt_key == "support_angle"
            || opt_key == "support_on_build_plate_only"
            || opt_key == "support_critical_regions_only"
            || opt_key == "support_remove_small_overhang"
            || opt_key == "enforce_support_layers"
            || opt_key == "support_filament"
            || opt_key == "support_line_width"
            || opt_key == "support_interface_top_layers"
            || opt_key == "support_interface_bottom_layers"
            || opt_key == "support_interface_pattern"
            || opt_key == "support_interface_loop_pattern"
            || opt_key == "support_interface_filament"
            // chameleon P2: toggling support_filament_matching changes what
            // interface_by_extruder holds (or whether it's populated at all), so
            // re-run posSupportMaterial exactly like a support_interface_filament change.
            || opt_key == "support_filament_matching"
            || opt_key == "support_interface_not_for_body"
            || opt_key == "support_interface_interlock"
            || opt_key == "support_interface_interlock_layers"
            || opt_key == "support_interface_interlock_beam_lines"
            || opt_key == "support_interface_spacing"
            || opt_key == "support_bottom_interface_spacing" //BBS
            || opt_key == "support_base_pattern"
            || opt_key == "support_style"
            || opt_key == "support_object_xy_distance"
            || opt_key == "support_object_first_layer_gap"
            || opt_key == "support_base_pattern_spacing"
            || opt_key == "support_expansion"
            || opt_key == "independent_support_layer_height" // Orca
            || opt_key == "support_threshold_angle"
            || opt_key == "support_threshold_overlap"
            || opt_key == "support_ironing"
            || opt_key == "support_ironing_pattern"
            || opt_key == "support_ironing_flow"
            || opt_key == "support_ironing_spacing"
            || opt_key == "support_ironing_inset"
            || opt_key == "support_ironing_direction"
            || opt_key == "raft_expansion"
            || opt_key == "raft_first_layer_density"
            || opt_key == "raft_first_layer_expansion"
            || opt_key == "bridge_no_support"
            || opt_key == "max_bridge_length"
            || opt_key == "initial_layer_line_width"
            || opt_key == "tree_support_auto_brim"
            || opt_key == "tree_support_brim_width"
            || opt_key == "tree_support_top_rate"
            || opt_key == "tree_support_branch_distance"
            || opt_key == "tree_support_branch_distance_organic"
            || opt_key == "tree_support_tip_diameter"
            || opt_key == "tree_support_branch_diameter"
            || opt_key == "tree_support_branch_diameter_organic"
            || opt_key == "tree_support_branch_diameter_angle"
            || opt_key == "tree_support_branch_angle"
            || opt_key == "tree_support_branch_angle_organic"
            || opt_key == "tree_support_angle_slow"
            || opt_key == "tree_support_wall_count"
            || opt_key == "stabilizer_supports"
            || opt_key == "stabilizer_ring_spacing"
            || opt_key == "stabilizer_points_per_ring"
            || opt_key == "stabilizer_tip_diameter"
            || opt_key == "stabilizer_tip_gap"
            || opt_key == "stabilizer_pillar_diameter"
            || opt_key == "stabilizer_max_island_width"
            || opt_key == "stabilizer_pillar_base_diameter"
            || opt_key == "stabilizer_bracing"
            || opt_key == "stabilizer_brace_max_unbraced"
            || opt_key == "stabilizer_brace_max_span"
            || opt_key == "stabilizer_column_shape"
            || opt_key == "stabilizer_column_width"
            || opt_key == "stabilizer_column_length"
            || opt_key == "stabilizer_column_min_height"
            || opt_key == "stabilizer_wall_loops"
            || opt_key == "stabilizer_infill_density"
            || opt_key == "stabilizer_infill_pattern"
            || opt_key == "stabilizer_rib_tine_spacing"
            || opt_key == "stabilizer_rib_grip_from"
            || opt_key == "support_fins"
            || opt_key == "support_fin_thickness"
            || opt_key == "support_fin_depth"
            || opt_key == "support_fin_height"
            || opt_key == "support_fin_spacing"
            || opt_key == "support_fin_gap"
            || opt_key == "support_fin_tine_spacing"
            || opt_key == "support_fin_tine_depth"
            || opt_key == "support_fin_tine_base_rows"
            || opt_key == "support_fin_lean_side_only") {
            steps.emplace_back(posSupportMaterial);
            // With fin walls the fins' footprint and these shared keys move the walls' held areas, which the
            // over-support classifier reads at slice time.
            if (this->has_fin_walls() && this->any_region_over_support())
                steps.emplace_back(posSlice);
        } else if (
               opt_key == "support_fin_walls"
            || opt_key == "support_fin_wall_spacing") {
            steps.emplace_back(posSupportMaterial);
            // The fin walls' held areas are support blockers, which the over-support classifier reads at slice time
            // (slice_support_annotations): re-slice for it, as for Enable supports.
            if (this->any_region_over_support())
                steps.emplace_back(posSlice);
        } else if (opt_key == "support_fin_wall_cutouts") {
            // Windows through the walls change only what they print: their footprint and held areas are those of
            // the solid walls, so the slices and the support blockers stay.
            steps.emplace_back(posSupportMaterial);
        } else if (
               opt_key == "support_anchors"
            || opt_key == "support_anchor_direction"
            || opt_key == "support_anchor_tip_diameter"
            || opt_key == "support_anchor_gap"
            || opt_key == "support_anchor_count"
            || opt_key == "support_anchor_spacing") {
            // Support anchors (Support/SupportAnchors.hpp) are added to the support layers after the generators.
            steps.emplace_back(posSupportMaterial);
            // Off or not decides whether the anchor paint is a support enforcer (append_anchor_paint_enforcers), which
            // the over-support classifier reads at slice time (slice_support_annotations): re-slice for it.
            if (opt_key == "support_anchors" && this->any_region_over_support())
                steps.emplace_back(posSlice);
        } else if (
               opt_key == "brim_fins"
            || opt_key == "brim_fin_radius"
            || opt_key == "brim_fin_height"
            || opt_key == "brim_fin_gap"
            || opt_key == "brim_fin_web_gap"
            || opt_key == "brim_fin_web_width"
            || opt_key == "brim_fin_web_layout"
            || opt_key == "brim_fin_web_offset"
            || opt_key == "brim_fin_corner_angle"
            || opt_key == "brim_fin_corner_radius"
            || opt_key == "brim_fin_count") {
            // Brim fins (Support/BrimFins.hpp) are added to the support layers after the other support; the brim, which
            // keeps out of their foot, follows (posSupportMaterial invalidates psSkirtBrim).
            steps.emplace_back(posSupportMaterial);
        } else if (
               opt_key == "hollow_interior"
            || opt_key == "hollow_shell_thickness") {
            steps.emplace_back(posSlice);
        } else if (
               opt_key == "bottom_shell_layers"
            || opt_key == "top_shell_layers") {

            steps.emplace_back(posSlice);
#if (0)
            const auto *old_shell_layers = old_config.option<ConfigOptionInt>(opt_key);
            const auto *new_shell_layers = new_config.option<ConfigOptionInt>(opt_key);
            assert(old_shell_layers && new_shell_layers);

            bool value_changed = (old_shell_layers->value == 0 && new_shell_layers->value > 0) ||
                                 (old_shell_layers->value > 0 && new_shell_layers->value == 0);

            if (value_changed && this->object_extruders().size() > 1) {
                steps.emplace_back(posSlice);
            }
            else if (m_print->config().spiral_mode && opt_key == "bottom_shell_layers") {
                // Changing the number of bottom layers when a spiral vase is enabled requires re-slicing the object again.
                // Otherwise, holes in the bottom layers could be filled, as is reported in GH #5528.
                steps.emplace_back(posSlice);
            }
#endif
        } else if (
               opt_key == "interface_shells"
            || opt_key == "under_top_infill_layers"
            || opt_key == "under_top_infill_density"
            || opt_key == "under_top_infill_scope"
            || opt_key == "under_top_infill_min_width"
            || opt_key == "flush_light_wall_protection"
            || opt_key == "flush_light_wall_depth"
            || opt_key == "flush_light_wall_brightness"
            || opt_key == "infill_multiline"
            || opt_key == "infill_combination"
            || opt_key == "infill_combination_max_layer_height"
            // top_shell_thickness / bottom_shell_thickness moved to the posSlice group above
            // (vertical paint-depth alignment fix) - posSlice already cascades forward to
            // posPrepareInfill, so they don't also need listing here.
            || opt_key == "minimum_sparse_infill_area"
            || opt_key == "sparse_infill_filament"
            || opt_key == "solid_infill_filament"
            || opt_key == "top_surface_filament"
            || opt_key == "bottom_surface_filament"
            || opt_key == "ironing_filament"
            || opt_key == "sparse_infill_line_width"
            || opt_key == "skin_infill_line_width"
            || opt_key == "skeleton_infill_line_width"
            || opt_key == "infill_direction"
            || opt_key == "solid_infill_direction"
            // Orca: the connected bodies (and the bridge anchors) are worked out in prepare_infill().
            || opt_key == "center_of_surface_pattern"
            || opt_key == "separated_infills"
            || opt_key == "top_layer_direction"
            || opt_key == "top_surface_expansion_margin"
            || opt_key == "top_surface_expansion_direction"
            || opt_key == "bottom_surface_expansion"
            || opt_key == "bottom_surface_expansion_margin"
            || opt_key == "bottom_surface_expansion_direction"
            || opt_key == "bottom_layer_direction"
            || opt_key == "align_infill_direction_to_model" 
            || opt_key == "extra_solid_infills"
            || opt_key == "ensure_vertical_shell_thickness"
            || opt_key == "bridge_angle"
            || opt_key == "internal_bridge_angle" // ORCA: Internal bridge angle override
            || opt_key == "relative_bridge_angle" // ORCA: Relative bridge angle
            || opt_key == "bridge_expansion_extra"
            //BBS
            || opt_key == "bridge_density"
            || opt_key == "internal_bridge_density") {
            steps.emplace_back(posPrepareInfill);
        } else if (
               opt_key == "top_surface_pattern"
            || opt_key == "undertop_surface_pattern"
            || opt_key == "bottom_surface_pattern"
            || opt_key == "top_surface_fill_order"
            || opt_key == "bottom_surface_fill_order"
            || opt_key == "top_surface_global_fill"
            || opt_key == "bottom_surface_global_fill"
            || opt_key == "internal_solid_infill_pattern"
            || opt_key == "bridge_pattern"
            || opt_key == "cantilever_bridge_pattern"
            || opt_key == "bridge_fill_order"
            || opt_key == "bridge_global_fill"
            || opt_key == "thick_wave_bridges"
            || opt_key == "external_fill_link_max_length"
            || opt_key == "infill_anchor"
            || opt_key == "infill_anchor_max"
            || opt_key == "top_surface_line_width"
            || opt_key == "bottom_surface_density"
            || opt_key == "initial_layer_line_width"
            || opt_key == "small_area_infill_flow_compensation"
            || opt_key == "lateral_lattice_angle_1"
            || opt_key == "lateral_lattice_angle_2"
            || opt_key == "infill_overhang_angle"
            || opt_key == "gyroid_optimized"
            || opt_key == "infill_complete_top") {
            steps.emplace_back(posInfill);
        } else if (opt_key == "sparse_infill_pattern"
                   || opt_key == "adaptive_infill_mode"
                   || opt_key == "adaptive_infill_interior_density"
                   || opt_key == "adaptive_infill_gradient"
                   || opt_key == "sparse_infill_smooth_factor"
                   // EdgeSlicer: bridge_over_infill() anchors internal bridges on the sparse infill lines, which the strategy changes.
                   || opt_key == "sparse_infill_strategy"
                   || opt_key == "symmetric_infill_y_axis"
                   || opt_key == "infill_shift_step"
                   || opt_key == "sparse_infill_rotate_template"
                   || opt_key == "solid_infill_rotate_template"
                   || opt_key == "lightning_overhang_angle"
                   || opt_key == "lightning_prune_angle"
                   || opt_key == "lightning_straightening_angle"
                   || opt_key == "skeleton_infill_density"
                   || opt_key == "skin_infill_density"
                   || opt_key == "infill_lock_depth"
                   || opt_key == "locked_skin_infill_pattern"
                   || opt_key == "locked_skeleton_infill_pattern"
                   || opt_key == "infill_instead_top_bottom_surfaces"
                   || opt_key == "skin_infill_depth") {
            steps.emplace_back(posPrepareInfill);
        } else if (opt_key == "sparse_infill_density") {
            // One likely wants to reslice only when switching between zero infill to simulate boolean difference (subtracting volumes),
            // normal infill and 100% (solid) infill.
            const auto *old_density = old_config.option<ConfigOptionPercent>(opt_key);
            const auto *new_density = new_config.option<ConfigOptionPercent>(opt_key);
            assert(old_density && new_density);
            //FIXME Vojtech is not quite sure about the 100% here, maybe it is not needed.
            if (is_approx(old_density->value, 0.) || is_approx(old_density->value, 100.) ||
                is_approx(new_density->value, 0.) || is_approx(new_density->value, 100.))
                steps.emplace_back(posPerimeters);
            steps.emplace_back(posPrepareInfill);
        } else if (opt_key == "top_surface_density") {
            // ORCA: 0% means no top solid fill, which switches off both the top surface expansion and the wall
            // removal over top surfaces. Only crossing zero matters; posPerimeters cascades to posPrepareInfill.
            const auto *old_density = old_config.option<ConfigOptionPercent>(opt_key);
            const auto *new_density = new_config.option<ConfigOptionPercent>(opt_key);
            assert(old_density && new_density);
            if (is_approx(old_density->value, 0.) || is_approx(new_density->value, 0.))
                steps.emplace_back(posPerimeters);
            // EdgeSlicer: posPrepareInfill, not upstream's posInfill - our bridge_over_infill() reads the top
            // density (prints_dense()), so a change has to re-run it.
            steps.emplace_back(posPrepareInfill);
        } else if (opt_key == "top_surface_expansion") {
            // ORCA: without the expansion the top fill never reaches the space freed by only_one_wall_top, so the
            // walls over top surfaces are kept. Only crossing zero matters; posPerimeters cascades to posPrepareInfill.
            const auto *old_expansion = old_config.option<ConfigOptionFloat>(opt_key);
            const auto *new_expansion = new_config.option<ConfigOptionFloat>(opt_key);
            assert(old_expansion && new_expansion);
            if (old_expansion->value <= 0. || new_expansion->value <= 0.)
                steps.emplace_back(posPerimeters);
            steps.emplace_back(posPrepareInfill);
        } else if (opt_key == "internal_solid_infill_line_width") {
            // This value is used for calculating perimeter - infill overlap, thus perimeters need to be recalculated.
            steps.emplace_back(posPerimeters);
            steps.emplace_back(posPrepareInfill);
        } else if (
               opt_key == "outer_wall_line_width"
            || opt_key == "wall_filament"
            || opt_key == "outer_wall_filament"
            || opt_key == "fuzzy_skin"
            || opt_key == "fuzzy_skin_thickness"
            || opt_key == "fuzzy_skin_point_distance"
            || opt_key == "fuzzy_skin_first_layer"
            || opt_key == "fuzzy_skin_mode"
            || opt_key == "fuzzy_skin_noise_type"
            || opt_key == "fuzzy_skin_scale"
            || opt_key == "fuzzy_skin_octaves"
            || opt_key == "fuzzy_skin_persistence"
            || opt_key == "fuzzy_skin_ripples_per_layer"
            || opt_key == "fuzzy_skin_ripple_offset"
            || opt_key == "fuzzy_skin_layers_between_ripple_offset"
            || opt_key == "detect_overhang_wall"
            || opt_key == "unsupported_wall_last"
            || opt_key == "overhang_reverse"
            || opt_key == "overhang_reverse_internal_only"
            || opt_key == "overhang_reverse_threshold"
            || opt_key == "wall_direction"
            || opt_key == "enable_overhang_speed"
            || opt_key == "overhang_shadow_inner_wall"
            || opt_key == "overhang_shadow_speed_ratio"
            || opt_key == "overhang_shadow_distance"
            || opt_key == "detect_thin_wall"
            // EdgeSlicer, Fine detail: region keys read by the perimeter generator.
            || opt_key == "fine_detail"
            || opt_key == "thin_feature_line_width"
            || opt_key == "thin_feature_min_size"
            || opt_key == "precise_outer_wall") {
            steps.emplace_back(posPerimeters);
            steps.emplace_back(posSupportMaterial);
        } else if (opt_key == "bridge_flow" || opt_key == "internal_bridge_flow") {
            steps.emplace_back(posPerimeters);
            steps.emplace_back(posInfill);
            steps.emplace_back(posSupportMaterial);
        } else if (opt_key == "bridge_line_width") {
            // Edge: upstream invalidates only posPrepareInfill, but bridging_flow() also sizes the
            // overhang walls (posPerimeters), the internal bridges (posPrepareInfill), the bridge
            // infill (posInfill) and the support's bridge perimeters, like bridge_flow does.
            steps.emplace_back(posPerimeters);
            steps.emplace_back(posPrepareInfill);
            steps.emplace_back(posInfill);
            steps.emplace_back(posSupportMaterial);
        } else if (
                opt_key == "wall_generator"
            || opt_key == "wall_transition_length"
            || opt_key == "wall_transition_filter_deviation"
            || opt_key == "wall_transition_angle"
            || opt_key == "wall_distribution_count"
            || opt_key == "wall_maximum_resolution"
            || opt_key == "wall_maximum_deviation"
            || opt_key == "min_feature_size"
            || opt_key == "min_length_factor"
            || opt_key == "min_bead_width"
            // EdgeSlicer, Fine detail: Cura's separate minimums.
            || opt_key == "min_odd_wall_line_width"
            || opt_key == "min_even_wall_line_width") {
            steps.emplace_back(posSlice);
        } else if (
               opt_key == "seam_position"
            || opt_key == "seam_prefer_part_joints"
            || opt_key == "seam_slope_type"
            || opt_key == "seam_slope_conditional"
            || opt_key == "scarf_angle_threshold"
            || opt_key == "scarf_overhang_threshold"
            || opt_key == "scarf_joint_speed"
            || opt_key == "scarf_joint_flow_ratio"
            || opt_key == "wipe_inward"
            || opt_key == "wipe_inward_distance"
            || opt_key == "retract_after_outer_wall"
            || opt_key == "seam_slope_start_height"
            || opt_key == "seam_slope_entire_loop"
            || opt_key == "seam_slope_min_length"
            || opt_key == "seam_slope_steps"
            || opt_key == "seam_slope_inner_walls"
            || opt_key == "support_speed"
            || opt_key == "support_interface_speed"
            || opt_key == "overhang_1_4_speed"
            || opt_key == "overhang_2_4_speed"
            || opt_key == "overhang_3_4_speed"
            || opt_key == "overhang_4_4_speed"
            || opt_key == "overhang_totally_speed"
            || opt_key == "bridge_speed"
            || opt_key == "internal_bridge_speed"
            || opt_key == "wave_bridge_speed"
            || opt_key == "outer_wall_speed"
            || opt_key == "small_perimeter_speed"
            || opt_key == "small_perimeter_threshold"
            || opt_key == "small_support_perimeter_speed"
            || opt_key == "small_support_perimeter_threshold"
            || opt_key == "sparse_infill_speed"
            || opt_key == "inner_wall_speed"
            || opt_key == "internal_solid_infill_speed"
            || opt_key == "top_surface_speed"
            // Ultra (over-support surfaces): flow ratio and speed are applied in GCode::_extrude,
            // so nothing sliced has to be redone.
            || opt_key == "over_support_flow"
            || opt_key == "over_support_speed"
            // EdgeSlicer, Fine detail: applied in GCode::_extrude only.
            || opt_key == "fine_detail_speed"
            // Bambu Studio 02.09.01.70 height slowdown: applied in GCode::_extrude only (BS PrintObject.cpp:1852-1859).
            || opt_key == "enable_height_slowdown"
            || opt_key == "slowdown_start_height"
            || opt_key == "slowdown_start_speed"
            || opt_key == "slowdown_start_acc"
            || opt_key == "slowdown_end_height"
            || opt_key == "slowdown_end_speed"
            || opt_key == "slowdown_end_acc"
            || opt_key == "bed_mesh_min"
            || opt_key == "bed_mesh_max"
            || opt_key == "adaptive_bed_mesh_margin"
            || opt_key == "bed_mesh_probe_distance"
            // Orca #11876: flow ratios are applied in GCode::_extrude only.
            || opt_key == "print_flow_ratio"
            || opt_key == "top_solid_infill_flow_ratio"
            || opt_key == "bottom_solid_infill_flow_ratio"
            || opt_key == "brim_flow_ratio"
            || opt_key == "spiral_starting_flow_ratio"
            || opt_key == "spiral_finishing_flow_ratio"
            // Edge: nothing sliced depends on it. Print::apply invalidates psWipeTower when the resolved
            // interface temperatures (Print::support_interface_temperatures) change.
            || opt_key == "support_interface_nozzle_temperature"
            // Bambu Studio 2.9.1 (PrintObject.cpp:1594): read by GCode::extrude_loop / extrude_support only.
            || opt_key == "apply_scarf_seam_on_circles"
            || opt_key == "support_ironing_speed"
            // EdgeSlicer, curved tops P3: the developer overrides. What they change is in the guard record
            // (curved_tops_guard_inputs), which Print::apply() compares and which re-plans the block when it
            // differs; with Developer mode off they are ignored and change nothing but the config block.
            || opt_key.rfind("curved_tops_dev_", 0) == 0
            // EdgeSlicer, curved tops P4: the same for the nozzle contact tolerance and the pattern (both in the
            // guard record; the head check reads the tolerance at export).
            || opt_key == "curved_tops_nozzle_tolerance"
            || opt_key == "curved_tops_pattern"
            // Object filament overrides (design note 4.1): read by GCode (ObjectFilamentOverrides) only.
            || opt_key.rfind("obj_", 0) == 0) {
            invalidated |= m_print->invalidate_step(psGCodeExport);
        } else if (opt_key == "brim_filament_id") {
            // Orca #17655: the brim filament affects only the brim, the tool ordering and the export, so the
            // sliced object and its supports are kept. (Edge has no belt printers.)
            invalidated |= m_print->invalidate_step(psSkirtBrim);
            invalidated |= m_print->invalidate_step(psWipeTower);
            invalidated |= m_print->invalidate_step(psGCodeExport);
        } else if (
               opt_key == "flush_into_infill"
            || opt_key == "flush_into_objects"
            || opt_key == "flush_into_support"
            || opt_key == "dithering_local_z_infill") {
            invalidated |= m_print->invalidate_step(psWipeTower);
            invalidated |= m_print->invalidate_step(psGCodeExport);
        } else if (
               opt_key == "object_prime_tower"
            || opt_key == "prime_tower_offset_x"
            || opt_key == "prime_tower_offset_y") {
            // Per-object prime towers (PR 5): which copies get a tower and where it stands, read by
            // Print::plan_object_towers() only. Nothing sliced depends on them; the skirt and the brims are laid
            // around the towers' outlines, as for prime_tower_per_object itself.
            invalidated |= m_print->invalidate_steps({ psWipeTower, psSkirtBrim });
            invalidated |= m_print->invalidate_step(psGCodeExport);
        } else {
            // for legacy, if we can't handle this option let's invalidate all steps
            this->invalidate_all_steps();
            invalidated = true;
        }
    }

    sort_remove_duplicates(steps);
    for (PrintObjectStep step : steps)
        invalidated |= this->invalidate_step(step);
    return invalidated;
}

bool PrintObject::invalidate_step(PrintObjectStep step)
{
	bool invalidated = Inherited::invalidate_step(step);

    // propagate to dependent steps
    if (step == posPerimeters) {
		invalidated |= this->invalidate_steps({ posPrepareInfill, posInfill, posIroning, posContouring, posSimplifyPath, posSimplifyInfill });
        invalidated |= m_print->invalidate_steps({ psSkirtBrim });
    } else if (step == posPrepareInfill) {
        invalidated |= this->invalidate_steps({ posInfill, posIroning, posContouring, posSimplifyPath, posSimplifyInfill });
    } else if (step == posInfill) {
        invalidated |= this->invalidate_steps({ posIroning, posContouring, posSimplifyInfill });
        invalidated |= m_print->invalidate_steps({ psSkirtBrim });
    } else if (step == posSlice) {
		invalidated |= this->invalidate_steps({ posPerimeters, posPrepareInfill, posInfill, posIroning, posContouring, posSupportMaterial, posSimplifyPath, posSimplifyInfill });
        invalidated |= m_print->invalidate_steps({ psSkirtBrim });
        m_slicing_params.valid = false;
        this->clear_local_z_plan();
    } else if (step == posSupportMaterial) {
        invalidated |= this->invalidate_steps({ posSimplifySupportPath });
        invalidated |= m_print->invalidate_steps({ psSkirtBrim });
        m_slicing_params.valid = false;
        // EdgeSlicer, curved tops (P2): the block is checked against the support layers, so new supports
        // re-plan it. Walls a block already cut are regenerated first (posPerimeters invalidates
        // posContouring), so a block now refused leaves an uncut planar top. Objects without curved
        // tops on invalidate exactly as before. Called from Print::apply(), under the state mutex the
        // slicing thread writes m_curved_tops_clipped under.
        if (m_config.curved_tops_enabled.value)
            invalidated |= this->invalidate_step(m_curved_tops_clipped ? posPerimeters : posContouring);
    }
    // The line about the "No top layers" paint is counted from the infill and the supports.
    if ((step == posSlice || step == posPerimeters || step == posPrepareInfill || step == posSupportMaterial) && m_model_object->is_open_top_painted())
        invalidated |= Inherited::invalidate_step(posDetectOverhangsForLift);

    // Wipe tower depends on the ordering of extruders, which in turn depends on everything.
    // It also decides about what the flush_into_infill / wipe_into_object / flush_into_support features will do,
    // and that too depends on many of the settings.
    invalidated |= m_print->invalidate_step(psWipeTower);
    // Invalidate G-code export in any case.
    invalidated |= m_print->invalidate_step(psGCodeExport);
    return invalidated;
}

bool PrintObject::invalidate_all_steps()
{
	// First call the "invalidate" functions, which may cancel background processing.
    bool result = Inherited::invalidate_all_steps() | m_print->invalidate_all_steps();
	// Then reset some of the depending values.
	m_slicing_params.valid = false;
    this->clear_local_z_plan();
	return result;
}

// ORCA: the area top_surface_expansion or bottom_surface_expansion adds to `surfaces`, by `distance` in `direction`.
// Each island of `slices` is grown and clipped separately, inside the island less its walls (`wall_band`) and `margin`:
// growing one island's surface across a gap into another - which may have no such surface at all, leaving a partially
// filled layer - is never allowed. An island whose surface is nowhere wider than `min_width` is left alone.
static ExPolygons expand_surfaces_by_island(const ExPolygons &surfaces, const ExPolygons &slices, double distance, double wall_band,
                                            double margin, float min_width, TopSurfaceExpansionDirection direction)
{
    ExPolygons grown;
    for (const ExPolygon &island : union_ex(slices)) {
        // The infill only exists inside the perimeters, so seed and measure from the infill region (the island minus
        // the wall band), not the raw slice: a section whose exposed surface is just the walls themselves is then
        // skipped instead of being flooded inward. Clip the layer's surfaces to the island first, to keep the boolean
        // ops proportional to the island.
        const ExPolygons infill_region  = wall_band > 0. ? offset_ex(island, -float(wall_band)) : ExPolygons{ island };
        const ExPolygons island_surface = intersection_ex(
            ClipperUtils::clip_clipper_polygons_with_subject_bbox(surfaces, get_extents(island).inflated(SCALED_EPSILON)),
            infill_region);
        if (opening_ex(island_surface, min_width).empty())
            continue; // no real surface infill in this section - never expand into it

        // Grow, then keep only what the configured direction allows, using the surface's own filled outline (same
        // outer edge, holes closed) to tell the two apart.
        // EdgeSlicer: miter joins with Clipper2's default miter limit of 2.
        ExPolygons expanded = offset_ex(island_surface, float(distance), jtMiter, 2.);
        if (direction != TopSurfaceExpansionDirection::InwardAndOutward) {
            ExPolygons outline;
            outline.reserve(island_surface.size());
            for (const ExPolygon &ex : island_surface)
                outline.emplace_back(ex.contour);
            outline = union_ex(outline);
            expanded = direction == TopSurfaceExpansionDirection::Inward ?
                intersection_ex(expanded, outline) :                  // only growth into the holes
                diff_ex(expanded, diff_ex(outline, island_surface));  // only growth past the outer edge
        }
        // hold the expansion clear of the walls by the configured margin
        const ExPolygons allowed = margin > 0. ? offset_ex(infill_region, -float(margin)) : infill_region;
        append(grown, intersection_ex(expanded, allowed));
    }
    return grown;
}

// This function analyzes slices of a region (SurfaceCollection slices).
// Each region slice (instance of Surface) is analyzed, whether it is supported or whether it is the top surface.
// Initially all slices are of type stInternal.
// Slices are compared against the top / bottom slices and regions and classified to the following groups:
// stTop          - Part of a region, which is not covered by any upper layer. This surface will be filled with a top solid infill.
// stBottomBridge - Part of a region, which is not fully supported, but it hangs in the air, or it hangs losely on a support or a raft.
// stBottom       - Part of a region, which is not supported by the same region, but it is supported either by another region, or by a soluble interface layer.
// stInternal     - Part of a region, which is supported by the same region type.
// If a part of a region is of stBottom and stTop, the stBottom wins.
bool PrintObject::fin_walls_active() const
{
    return this->has_fin_walls() && ! this->has_raft() && m_layers.size() >= 2 && m_shared_object == nullptr;
}

std::shared_ptr<const fins::WallPlan> PrintObject::fin_wall_plan() const
{
    if (! this->fin_walls_active())
        return nullptr;
    if (m_fin_wall_plan != nullptr)
        return m_fin_wall_plan;
    return fins::plan_fin_walls(*this, [this]() { const_cast<PrintObject *>(this)->throw_if_canceled(); });
}

std::shared_ptr<const fins::FinStepPlan> PrintObject::fin_step_plan(const std::function<void()> &throw_if_canceled) const
{
    if (! this->has_fins() || this->has_raft() || m_layers.size() < 2)
        return nullptr;
    if (m_fin_step_plan != nullptr)
        return m_fin_step_plan;
    std::shared_ptr<const fins::FinStepPlan> p = fins::make_fin_step_plan(*this, throw_if_canceled);
    if (m_fin_step_open)
        m_fin_step_plan = p;
    return p;
}

void PrintObject::append_fin_wall_obstacles(std::vector<Polygons> &obstacles) const
{
    if (! this->fin_walls_active())
        return;
    const std::shared_ptr<const fins::WallPlan> plan = this->fin_wall_plan();
    if (plan == nullptr || std::all_of(plan->footprint.begin(), plan->footprint.end(), [](const ExPolygons &f) { return f.empty(); }))
        return;
    const fins::WallSettings st = fins::wall_settings_of(*this);
    if (obstacles.size() < plan->footprint.size())
        obstacles.resize(plan->footprint.size());
    for (size_t i = 0; i < plan->footprint.size(); ++i)
        if (! plan->footprint[i].empty())
            polygons_append(obstacles[i], offset(plan->footprint[i], scaled<float>(st.fin.gap + st.fin.line_width)));
}

void PrintObject::append_fin_wall_blockers(std::vector<Polygons> &blockers) const
{
    if (! this->fin_walls_active())
        return;
    const std::shared_ptr<const fins::WallPlan> plan = this->fin_wall_plan();
    if (plan == nullptr || std::all_of(plan->held.begin(), plan->held.end(), [](const ExPolygons &h) { return h.empty(); }))
        return;
    if (blockers.size() < plan->held.size())
        blockers.resize(plan->held.size());
    for (size_t i = 0; i < plan->held.size(); ++i)
        if (! plan->held[i].empty())
            polygons_append(blockers[i], to_polygons(plan->held[i]));
}

void PrintObject::slice_support_annotations(std::vector<Polygons> &enforcers, std::vector<Polygons> &blockers) const
{
    // Deliberately the same recipe as SupportAnnotations in Support/SupportMaterial.cpp: the
    // sliced enforcer / blocker volumes plus the painted facets, and the same blocker expansion,
    // so "blocked here" means the same thing to the classifier and to the generator.
    enforcers = this->slice_support_enforcers();
    blockers  = this->slice_support_blockers();
    this->project_and_append_custom_facets(false, EnforcerBlockerType::ENFORCER, enforcers);
    this->project_and_append_custom_facets(false, EnforcerBlockerType::BLOCKER, blockers);
    // The overhangs the fin walls hold get no support (no-op with the walls off).
    this->append_fin_wall_blockers(blockers);
    // Painted anchor points enforce support too (as in the generators).
    this->append_anchor_paint_enforcers(enforcers);
    for (Polygons &blocker : blockers)
        if (! blocker.empty())
            blocker = expand(union_(blocker), float(1000. * SCALED_EPSILON));
}

void PrintObject::append_anchor_paint_enforcers(std::vector<Polygons> &enforcers) const
{
    // Off: the anchor paint does nothing at all, as before.
    if (m_config.support_anchors.value == samOff)
        return;
    std::vector<Polygons> painted;
    this->project_and_append_custom_facets(false, EnforcerBlockerType::ANCHOR, painted);
    if (painted.empty())
        return;
    // Exactly like enforcer paint (owner 2026-12-16): no blocker is taken out here. The generators add the enforcer
    // areas after they have removed the blockers from the overhangs, so anchor paint wins over support blockers,
    // blocker paint and the fin walls' held areas, as enforcer paint does.
    if (enforcers.size() < painted.size())
        enforcers.resize(painted.size());
    for (size_t i = 0; i < painted.size(); ++ i)
        if (! painted[i].empty())
            polygons_append(enforcers[i], std::move(painted[i]));
}

// Ultra (over-support surfaces, Stage 5): over_support_surfaces moved to PrintRegionConfig so a
// PART can carry it. Anything that needs the object-wide answer - "is this feature in play on
// this object at all" - asks here rather than the object config, which no longer has the key.
bool PrintObject::any_region_over_support() const
{
    if (m_shared_regions == nullptr)
        return false;
    for (size_t i = 0; i < this->num_printing_regions(); ++ i)
        if (this->printing_region(i).config().over_support_surfaces.value)
            return true;
    return false;
}

// Ultra (over-support surfaces / walls): decide, once per object, whether an overhang on this
// object is really landing on support material rather than hanging over air. The support
// generator runs AFTER slicing (Print::process), so its contact areas do not exist yet - this is
// a slice-time reconstruction, and the spec says what it can and cannot see.
//
// The predicate is deliberately the one detect_surfaces_type's soluble path already uses to decide
// "this bottom is fully supported", only at a NON-zero top Z distance: same support types, same
// bridge_no_support / tree filters. At a zero gap the surface is stBottom anyway and there is
// nothing for this feature to do.
// docs/superpowers/specs/2026-09-05-over-support-surfaces.md
PrintObject::OverSupportSettings PrintObject::over_support_settings() const
{
    OverSupportSettings s;
    // Stage 5: over_support_surfaces is a PrintRegionConfig key, so "this object wants the
    // feature" is "at least one of its parts does". The per-part decision is made by the two
    // consumers - detect_surfaces_type per region, PerimeterGenerator off its own region config;
    // this object-wide OR only decides whether the shared reconstruction is worth building.
    s.on = this->any_region_over_support() && this->has_support() &&
           m_config.support_top_z_distance.value > 0;
    if (! s.on)
        return s;
    // Auto support types put support under every overhang they detect, and a bottom bridge is
    // an overhang by construction. Manual (painted) types only support what the user enforced.
    s.is_auto = is_auto(m_config.support_type.value);
    // How a generator refuses to support a bridge is not the same in both of them, and the
    // classifier has to follow each one or it will call a face "over support" that nothing will be
    // under. Read off the two call sites:
    //   normal(auto)          SupportMaterial.cpp - `if (bridge_no_support) remove_bridges_from_
    //                         contacts(...)`, which takes NO length and drops every bridge it can
    //                         detect. The feature stands down for the whole object.
    //   tree(auto), every     TreeSupport.cpp - `if (max_bridge_length > 0) remove_bridges_from_
    //   style                 contacts(..., max_bridge_length, ...)`: a bottom bridge shorter than
    //                         max_bridge_length in BOTH directions, and a straight perimeter segment
    //                         anchored at both ends and that short, get no support and stay real
    //                         bridges; a longer one is supported. Not gated on bridge_no_support,
    //                         and max_bridge_length defaults to 10 mm, so a gate that demanded 0
    //                         here switched the feature off on every tree profile. ORGANIC trees
    //                         take the same path: TreeSupport3D's generate_support_areas() calls
    //                         TreeSupport::detect_overhangs() (its own length-less generate_
    //                         overhangs() is compiled out), so bridge_no_support never reached an
    //                         organic tree. Orca #11295 made the GUI say so (max_bridge_length shown
    //                         and bridge_no_support hidden for every tree style); before it, this
    //                         classifier keyed organic trees on bridge_no_support.
    // s.bridgeable is that length, scaled; 0 means nothing is bridgeable.
    if (s.is_auto) {
        if (m_config.support_type.value == stNormalAuto) {
            s.is_auto &= ! m_config.bridge_no_support.value;
        } else if (m_config.support_type.value == stTreeAuto) {
            s.is_auto &= (m_config.support_interface_top_layers.value > 0 &&
                          m_config.support_critical_regions_only.value == false);
            if (m_config.max_bridge_length.value > 0)
                s.bridgeable = scale_(m_config.max_bridge_length.value);
        }
    }
    this->slice_support_annotations(s.enforcers, s.blockers);
    // With a manual support type and nothing enforced there is no support anywhere, so every
    // overhang stays a true bridge and the whole pass switches itself off.
    s.active = s.is_auto || std::any_of(s.enforcers.begin(), s.enforcers.end(),
                                        [](const Polygons &p) { return ! p.empty(); });
    return s;
}

// Ultra (over-support walls): turn the settings above into one Polygons per layer - the region of
// the plane that will have support material under it. The auto case is "everywhere", represented
// as the layer's own bounding box grown well past the walls, so that the perimeter generator has a
// single code path (intersect with this) and no special case for "the whole layer".
void PrintObject::build_over_support_below()
{
    this->clear_over_support_below();
    const OverSupportSettings s = this->over_support_settings();
    if (! s.active)
        return;
    m_over_support_bridgeable = s.bridgeable;
    if (m_layers.empty())
        return;
    // Indexed by Layer::id(), which starts at raft_layers() and not at 0, so that the perimeter
    // generator can look it up from the layer it is working on. The enforcer / blocker vectors are
    // indexed by the position in m_layers - that is how slice_volumes_at_layers builds them - hence
    // the two different subscripts below.
    m_over_support_below.assign(size_t(m_layers.back()->id()) + 1, Polygons());
    static const Polygons no_polygons;
    for (size_t i = 0; i < m_layers.size(); ++ i) {
        // The first layer sits on the plate, never on support.
        if (i == 0 || m_layers[i]->lower_layer == nullptr)
            continue;
        const Polygons &blockers  = i < s.blockers.size()  ? s.blockers[i]  : no_polygons;
        const Polygons &enforcers = i < s.enforcers.size() ? s.enforcers[i] : no_polygons;
        Polygons region;
        if (s.is_auto) {
            BoundingBox bbox = get_extents(m_layers[i]->lslices);
            if (! bbox.defined)
                continue;
            bbox.offset(scale_(10.));
            region = { Polygon(bbox.polygon()) };
        } else {
            region = enforcers;
        }
        if (region.empty())
            continue;
        if (! blockers.empty())
            region = diff(region, blockers);
        m_over_support_below[size_t(m_layers[i]->id())] = std::move(region);
    }
}

void PrintObject::clear_over_support_below()
{
    m_over_support_below.clear();
    m_over_support_bridgeable = 0;
}

const Polygons* PrintObject::over_support_below(size_t layer_id) const
{
    if (layer_id >= m_over_support_below.size() || m_over_support_below[layer_id].empty())
        return nullptr;
    return &m_over_support_below[layer_id];
}

// A layer is still bottom while its index is below bottom_shell_layers or its underside is less than
// bottom_shell_thickness above the underside of the first layer. That is the test the bottom shell of any other
// print follows (discover_vertical_shells() and discover_horizontal_shells() below: "m_layers[n]->bottom_z() -
// bottom_z < bottom_shell_thickness - EPSILON"), and what makes the bottom at least as thick as asked. As there,
// the thickness adds to a bottom and does not make one: with no bottom layers there is no bottom.
size_t PrintObject::spiral_vase_bottom_layers(const PrintRegionConfig &region_config) const
{
    const int bottom_shell_layers = region_config.bottom_shell_layers.value;
    if (bottom_shell_layers <= 0 || m_layers.empty())
        return 0;
    size_t         num_layers = std::min(size_t(bottom_shell_layers), m_layers.size());
    const coordf_t bottom_z   = m_layers.front()->bottom_z();
    while (num_layers < m_layers.size() && m_layers[num_layers]->bottom_z() - bottom_z < region_config.bottom_shell_thickness.value - EPSILON)
        ++ num_layers;
    return num_layers;
}

void PrintObject::detect_surfaces_type()
{
    // Filled again below, by all the regions.
    for (Layer *layer : m_layers)
        layer->open_tops_made.clear();
    BOOST_LOG_TRIVIAL(info) << "Detecting solid surfaces..." << log_memory_info();

    // Interface shells: the intersecting parts are treated as self standing objects supporting each other.
    // Each of the objects will have a full number of top / bottom layers, even if these top / bottom layers
    // are completely hidden inside a collective body of intersecting parts.
    // This is useful if one of the parts is to be dissolved, or if it is transparent and the internal shells
    // should be visible.
    bool spiral_mode      = this->print()->config().spiral_mode.value;
    // Paint Depth Stage 2 (Task 3 item 1): a bounded painted claim needs solid skin at its
    // color Z-interfaces (bleed path (c)) exactly the way interface_shells already provides
    // for any region boundary - see PrintObject::has_bounded_paint_depth()'s comment (Print.hpp)
    // for why this ORs into the existing flag instead of a scoped reclassification.
    // Follow-up (item 1, shell-setting-and-gapfill-report.md): gated on paint_depth_solid_
    // interfaces (default true = today's behavior) so the user can trade the bleed guarantee
    // for less solid material/time when the forced solid shells cost more than they're worth.
    bool interface_shells = ! spiral_mode && (m_config.interface_shells.value ||
        (this->has_bounded_paint_depth() && m_config.paint_depth_solid_interfaces.value));
    const size_t num_layers = spiral_mode ? this->spiral_vase_bottom_layers(this->printing_region(0).config()) : m_layers.size();

    // Ultra (over-support surfaces): the slice-time reconstruction of "where will support land",
    // shared with the wall classifier - see PrintObject::over_support_settings().
    // docs/superpowers/specs/2026-09-05-over-support-surfaces.md
    // Stage 5 moved over_support_surfaces itself into PrintRegionConfig, so a PART carries the
    // switch. Everything else in the predicate - support exists, the top Z gap is non-zero, the
    // generator will actually carry the face, the enforcers and the blockers - is a property of
    // the OBJECT and stays in over_support_settings(); only the switch is read per region, in the
    // loop below. over_support_settings()::on is the OR of the parts' switches, so with the
    // feature off nowhere the enforcer / blocker projection is not run at all.
    const OverSupportSettings    over_support             = this->over_support_settings();
    const bool                   over_support_type_ok     = over_support.is_auto;
    const bool                   over_support_object_ok   = over_support.active;
    const coord_t                over_support_bridgeable  = over_support.bridgeable;
    const std::vector<Polygons> &over_support_enforcers   = over_support.enforcers;
    const std::vector<Polygons> &over_support_blockers    = over_support.blockers;
    // Modifier support groups, PR 5: where a 0 mm modifier group's interface reaches the part, its
    // bottom is printed as at an object-wide 0 mm gap - a plain bottom, not a bridge. Empty otherwise.
    const std::vector<Polygons>  zero_gap_bottoms         = this->support_group_zero_gap_bottom_areas();

    // ORCA: Narrow-feature filtering belongs to the physical top, before modifier
    // ownership splits it. Opening each region separately also rounds its
    // artificial borders, leaving cracks when the regions are joined again.
    // Filter each physical component once per relevant wall-width radius,
    // then distribute it to its owning regions.
    // Edge: not with interface shells, the user's or those of a bounded paint depth, where each region has tops of its own.
    std::vector<std::vector<ExPolygons>> region_tops;
    if (! interface_shells && ! spiral_mode && PrintObject::clip_multipart_objects &&
        this->num_printing_regions() > 1 && m_layers.size() > 1) {
        region_tops.resize(m_layers.size());
        tbb::parallel_for(size_t(0), m_layers.size() - 1, [this, &region_tops](size_t layer_id) {
            m_print->throw_if_canceled();
            const Layer     &layer   = *m_layers[layer_id];
            const Layer     &upper   = *m_layers[layer_id + 1];
            const ExPolygons exposed = diff_ex(layer.lslices, upper.lslices, ApplySafetyOffset::Yes);
            if (exposed.empty())
                return;
            std::vector<ExPolygons> &top_by_region = region_tops[layer_id];
            top_by_region.resize(layer.regions().size());

            struct Owner {
                size_t      region_id;
                float       radius;
                BoundingBox box;
            };
            std::vector<Owner>                                owners;
            std::vector<AABBTreeIndirect::BoundingBoxWrapper> boxes;
            for (size_t region_id = 0; region_id < layer.regions().size(); ++ region_id) {
                const LayerRegion *region = layer.regions()[region_id];
                if (region->slices.empty() || region->region().config().counterbore_hole_bridging.value == chbFilled)
                    continue;
                const float radius = region->flow(frExternalPerimeter).scaled_width() / 10.f;
                for (const Surface &surface : region->slices.surfaces) {
                    const BoundingBox box = get_extents(surface.expolygon);
                    boxes.emplace_back(owners.size(), box);
                    owners.push_back({ region_id, radius, box });
                }
            }
            using OwnerTree = AABBTreeIndirect::Tree<2, coord_t>;
            OwnerTree tree;
            tree.build_modify_input(boxes);
            // Narrow the mask down the tree so each owner receives only local geometry.
            // Final ownership is resolved once per region, even if it has many exposed components.
            auto distribute = [&owners, &top_by_region](auto &&self, const OwnerTree &targets, size_t node_id, const Polygons &mask) -> void {
                const OwnerTree::Node &node = targets.node(node_id);
                const BoundingBox      box(node.bbox.min(), node.bbox.max());
                const Polygons         local = ClipperUtils::clip_clipper_polygons_with_subject_bbox_keep_orientation(mask, box);
                if (local.empty())
                    return;
                if (node.is_leaf())
                    append(top_by_region[owners[node.idx].region_id], intersection_ex(local, Polygons{ box.polygon() }));
                else {
                    self(self, targets, OwnerTree::left_child_idx(node_id), local);
                    self(self, targets, OwnerTree::right_child_idx(node_id), local);
                }
            };
            for (const ExPolygon &component : exposed) {
                const BoundingBox            box = get_extents(component);
                const OwnerTree::BoundingBox query(box.min, box.max);
                std::map<float, std::vector<AABBTreeIndirect::BoundingBoxWrapper>> by_radius;
                AABBTreeIndirect::traverse(tree, AABBTreeIndirect::intersecting(query), [&owners, &by_radius](const OwnerTree::Node &node) {
                    const Owner &owner = owners[node.idx];
                    by_radius[owner.radius].emplace_back(node.idx, owner.box);
                    return true;
                });
                for (auto &[radius, candidates] : by_radius) {
                    const ExPolygons physical{ component };
                    ExPolygons       mask = intersection_ex(opening_ex(physical, radius), physical);
                    if (candidates.size() == 1) {
                        append(top_by_region[owners[candidates.front().idx()].region_id], std::move(mask));
                    } else {
                        OwnerTree targets;
                        targets.build_modify_input(candidates);
                        distribute(distribute, targets, 0, to_polygons(mask));
                    }
                }
            }
            for (size_t region_id = 0; region_id < top_by_region.size(); ++ region_id)
                if (! top_by_region[region_id].empty())
                    top_by_region[region_id] = intersection_ex(top_by_region[region_id], to_expolygons(layer.regions()[region_id]->slices.surfaces));
        });
        m_print->throw_if_canceled();
    }

    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
        // Ultra (over-support surfaces, Stage 5): per PART, i.e. per region. A part whose config
        // carries over_support_surfaces gets its own PrintRegion, so its bottoms are reclassified
        // and its neighbour's are not. over_support.active already folds in "an auto type, or at
        // least one enforcer somewhere": with a manual support type and nothing enforced there is
        // no support anywhere, so every bottom stays a true bridge and the pass switches off.
        const bool over_support_on     = this->printing_region(region_id).config().over_support_surfaces.value;
        const bool over_support_auto   = over_support_on && over_support_type_ok;
        const bool over_support_active = over_support_on && over_support_object_ok;
        BOOST_LOG_TRIVIAL(debug) << "Detecting solid surfaces for region " << region_id << " in parallel - start";
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
        for (Layer *layer : m_layers)
            layer->m_regions[region_id]->export_region_fill_surfaces_to_svg_debug("1_detect_surfaces_type-initial");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

        // If interface shells are allowed, the region->surfaces cannot be overwritten as they may be used by other threads.
        // Cache the result of the following parallel_loop.
        std::vector<Surfaces> surfaces_new;
        if (interface_shells)
            surfaces_new.assign(num_layers, Surfaces());

        tbb::parallel_for(
            // Reserve the last vase bottom layer for the top surface if there is more than one.
            tbb::blocked_range<size_t>(0, spiral_mode && num_layers > 1 ? num_layers - 1 : num_layers),
            [this, region_id, interface_shells, &surfaces_new, &region_tops, over_support_active, over_support_auto, over_support_bridgeable,
             &over_support_enforcers, &over_support_blockers, &zero_gap_bottoms](const tbb::blocked_range<size_t>& range) {
                // If we have soluble support material, don't bridge. The overhang will be squished against a soluble layer separating
                // the support from the print.
                // BBS: the above logic only applys for normal(auto) support. Complete logic:
                // 1. has support, top z distance=0 (soluble material), auto support
                // 2. for normal(auto), bridge_no_support is off
                // 3. for tree(auto), interface top layers=0, max bridge length=0, support_critical_regions_only=false (only in this way the bridge is fully supported)
                bool bottom_is_fully_supported = this->has_support() && m_config.support_top_z_distance.value == 0 && is_auto(m_config.support_type.value);
                if (m_config.support_type.value == stNormalAuto)
                    bottom_is_fully_supported &= !m_config.bridge_no_support.value;
                else if (m_config.support_type.value == stTreeAuto) {
                    bottom_is_fully_supported &= (m_config.support_interface_top_layers.value > 0 && m_config.max_bridge_length.value == 0 && m_config.support_critical_regions_only.value==false);
                }
                SurfaceType surface_type_bottom_other = bottom_is_fully_supported ? stBottom : stBottomBridge;
                for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++ idx_layer) {
                    m_print->throw_if_canceled();
                    // BOOST_LOG_TRIVIAL(trace) << "Detecting solid surfaces for region " << region_id << " and layer " << layer->print_z;
                    Layer       *layer  = m_layers[idx_layer];
                    LayerRegion *layerm = layer->m_regions[region_id];
                    // comparison happens against the *full* slices (considering all regions)
                    // unless internal shells are requested
                    Layer       *upper_layer = layer->upper_layer;
                    Layer       *lower_layer = (idx_layer > 0) ? m_layers[idx_layer - 1] : nullptr;
                    // collapse very narrow parts (using the safety offset in the diff is not enough)
                    const float offset = layerm->flow(frExternalPerimeter).scaled_width() / 10.f;

                    ExPolygons     layerm_slices_surfaces = to_expolygons(layerm->slices.surfaces);
                    // no_perimeter_full_bridge allow to put bridges where there are nothing, hence adding area to slice, that's why we need to start from the result of PerimeterGenerator.
                    if (layerm->region().config().counterbore_hole_bridging.value == chbFilled) {
                        layerm_slices_surfaces = union_ex(layerm_slices_surfaces, to_expolygons(layerm->fill_surfaces.surfaces));
                    }

                    // find top surfaces (difference between current surfaces
                    // of current layer and upper one)
                    Surfaces top;
                    if (upper_layer) {
                        if (! region_tops.empty() && layerm->region().config().counterbore_hole_bridging.value != chbFilled) {
                            if (! region_tops[idx_layer].empty())
                                surfaces_append(top, std::move(region_tops[idx_layer][region_id]), stTop);
                        } else {
                            ExPolygons upper_slices = interface_shells ?
                                diff_ex(layerm_slices_surfaces, upper_layer->m_regions[region_id]->slices.surfaces, ApplySafetyOffset::Yes) :
                                diff_ex(layerm_slices_surfaces, upper_layer->lslices, ApplySafetyOffset::Yes);
                            surfaces_append(top, opening_ex(upper_slices, offset), stTop);
                        }
                    } else {
                        // if no upper layer, all surfaces of this one are solid
                        // we clone surfaces because we're going to clear the slices collection
                        top = layerm->slices.surfaces;
                        for (Surface &surface : top)
                            surface.surface_type = stTop;
                    }

                    // Find bottom surfaces (difference between current surfaces of current layer and lower one).
                    Surfaces bottom;
                    if (lower_layer) {
#if 0
                        //FIXME Why is this branch failing t\multi.t ?
                        Polygons lower_slices = interface_shells ?
                            to_polygons(lower_layer->get_region(region_id)->slices.surfaces) :
                            to_polygons(lower_layer->slices);
                        surfaces_append(bottom,
                            opening_ex(diff(layerm_slices_surfaces, lower_slices, true), offset),
                            surface_type_bottom_other);
#else
                        // Any surface lying on the void is a true bottom bridge (an overhang)
                        surfaces_append(
                            bottom,
                            opening_ex(
                                diff_ex(layerm_slices_surfaces, lower_layer->lslices, ApplySafetyOffset::Yes),
                                offset),
                            surface_type_bottom_other);
                        // if user requested internal shells, we need to identify surfaces
                        // lying on other slices not belonging to this region
                        if (interface_shells) {
                            // non-bridging bottom surfaces: any part of this layer lying
                            // on something else, excluding those lying on our own region
                            surfaces_append(
                                bottom,
                                opening_ex(
                                    diff_ex(
                                        intersection(layerm_slices_surfaces, lower_layer->lslices), // supported
                                        lower_layer->m_regions[region_id]->slices.surfaces,
                                        ApplySafetyOffset::Yes),
                                    offset),
                                stBottom);
                        }
#endif
                    } else {
                        // if no lower layer, all surfaces of this one are solid
                        // we clone surfaces because we're going to clear the slices collection
                        bottom = layerm->slices.surfaces;
                        for (Surface &surface : bottom)
                            surface.surface_type = stBottom;
                    }

                    // Modifier support groups, PR 5: the part of a bottom bridge inside a 0 mm group's
                    // area lands directly on its interface, so it is a plain bottom there.
                    if (lower_layer != nullptr && idx_layer < zero_gap_bottoms.size() && ! zero_gap_bottoms[idx_layer].empty() && ! bottom.empty()) {
                        const Polygons &area = zero_gap_bottoms[idx_layer];
                        Surfaces retyped;
                        retyped.reserve(bottom.size());
                        for (Surface &surface : bottom) {
                            if (surface.surface_type != stBottomBridge) {
                                retyped.emplace_back(std::move(surface));
                                continue;
                            }
                            ExPolygons in = intersection_ex(surface.expolygon, area);
                            if (in.empty()) {
                                retyped.emplace_back(std::move(surface));
                                continue;
                            }
                            ExPolygons rest = diff_ex(surface.expolygon, area);
                            Surface templ(surface);
                            templ.surface_type = stBottom;
                            surfaces_append(retyped, std::move(in), templ);
                            if (! rest.empty())
                                surfaces_append(retyped, std::move(rest), surface);
                        }
                        bottom = std::move(retyped);
                    }

                    // Ultra (over-support surfaces): retype the part of every bottom bridge that
                    // lands on support. What is left over - blocked by the user, or outside an
                    // enforcer under a manual support type - stays a true bridge and keeps the
                    // bridge settings. The first layer never reaches here (it has no lower layer
                    // and is already stBottom); it is on the plate, not on support.
                    if (over_support_active && lower_layer != nullptr && ! bottom.empty()) {
                        static const Polygons no_polygons;
                        const Polygons &blockers  = idx_layer < over_support_blockers.size()  ? over_support_blockers[idx_layer]  : no_polygons;
                        const Polygons &enforcers = idx_layer < over_support_enforcers.size() ? over_support_enforcers[idx_layer] : no_polygons;
                        // The generators measure the fill surface, which sits inside the walls; take
                        // the walls off the slice's bounding box before comparing.
                        const coord_t wall_band = 2 * coord_t(layerm->region().config().wall_loops.value) *
                                                  coord_t(layerm->flow(frPerimeter).scaled_spacing());
                        auto bridgeable = [over_support_bridgeable, wall_band](const Surface &surface) {
                            if (over_support_bridgeable <= 0)
                                return false;
                            const Vec2crd size = get_extents(surface.expolygon).size();
                            return size.x() - wall_band < over_support_bridgeable && size.y() - wall_band < over_support_bridgeable;
                        };
                        if (over_support_auto && blockers.empty()) {
                            // The common case: everything hanging over air on this layer will get
                            // support under it. Retype in place so no new polygon boundary and no
                            // sliver can be introduced by the classification itself.
                            for (Surface &surface : bottom)
                                if (surface.surface_type == stBottomBridge && ! bridgeable(surface))
                                    surface.surface_type = stBottomOverSupport;
                        } else if (over_support_auto || ! enforcers.empty()) {
                            Surfaces retyped;
                            retyped.reserve(bottom.size());
                            for (Surface &surface : bottom) {
                                if (surface.surface_type != stBottomBridge || bridgeable(surface)) {
                                    retyped.emplace_back(std::move(surface));
                                    continue;
                                }
                                ExPolygons over = over_support_auto ? ExPolygons{ surface.expolygon }
                                                                    : intersection_ex(surface.expolygon, enforcers);
                                if (! blockers.empty())
                                    over = diff_ex(over, blockers);
                                if (over.empty()) {
                                    retyped.emplace_back(std::move(surface));
                                    continue;
                                }
                                ExPolygons rest = diff_ex(surface.expolygon, over);
                                Surface templ(surface);
                                templ.surface_type = stBottomOverSupport;
                                surfaces_append(retyped, std::move(over), templ);
                                if (! rest.empty())
                                    surfaces_append(retyped, std::move(rest), surface);
                            }
                            bottom = std::move(retyped);
                        }
                    }

                    // now, if the object contained a thin membrane, we could have overlapping bottom
                    // and top surfaces; let's do an intersection to discover them and consider them
                    // as bottom surfaces (to allow for bridge detection)
                    if (! top.empty() && ! bottom.empty()) {
                        const auto cracks = intersection_ex(top, bottom);
                        if (!cracks.empty()) {
                            if (lower_layer) { // Only detect small cracks for non-first layer, because first layer should always be bottom
                                const float small_crack_threshold = -layerm->flow(frExternalPerimeter).scaled_width() * 1.5;
                                
                                for (const auto& crack : cracks) {
                                    if (offset_ex(crack, small_crack_threshold).empty()) {
                                        // For small cracks, if it's part of a large bottom surface, then it should be added to bottom as well
                                        if (std::any_of(bottom.begin(), bottom.end(), [&crack, small_crack_threshold](const Surface& s) {
                                                const auto& se = s.expolygon;
                                                return diff_ex(crack, se, ApplySafetyOffset::Yes).empty()
                                                    && se.area() > crack.area() * 2
                                                    && !offset_ex(diff_ex(se, crack), small_crack_threshold).empty();
                                        })) continue;

                                        // Crack too small, leave it as part of the top surface, remove it from bottom surfaces
                                        Surfaces bot_tmp;
                                        for (auto& b : bottom) {
                                            surfaces_append(bot_tmp, diff_ex(b.expolygon, offset_ex(crack, -small_crack_threshold)), b.surface_type);
                                        }
                                        bottom = std::move(bot_tmp);
                                    }
                                }
                            }

                            Polygons top_polygons = to_polygons(std::move(top));
                            top.clear();
                            surfaces_append(top, diff_ex(top_polygons, bottom), stTop);
                        }
                    }

                    const PrintRegionConfig &region_config = layerm->region().config();
                    // Walls are laid out on spacing, not width; and the one-wall options leave a single wall over the
                    // surfaces they act on, which is exactly the situation handled by the expansions below.
                    auto wall_band_of = [layerm, &region_config](bool only_one_wall) {
                        const int wall_loops = only_one_wall ? std::min(region_config.wall_loops.value, 1) : region_config.wall_loops.value;
                        return wall_loops <= 0 ? 0. :
                            double(layerm->flow(frExternalPerimeter).scaled_width()) +
                            double(layerm->flow(frPerimeter).scaled_spacing()) * double(wall_loops - 1);
                    };

                    // ORCA: Grow the bottom surfaces above the first layer by bottom_surface_expansion, so the bottom or
                    // bridge infill runs across the parts a bottom surface rests on. A piece no wider than ~2 infill lines,
                    // as an overhanging slope leaves on each layer, is not grown, and a top surface is never claimed.
                    const double bottom_expansion = region_config.bottom_surface_expansion.value;
                    if (bottom_expansion > 0. && lower_layer != nullptr && region_config.bottom_shell_layers.value > 0 && ! bottom.empty()) {
                        const float min_bottom = float(layerm->flow(frSolidInfill).scaled_width());
                        ExPolygons  claimed    = union_ex(to_expolygons(top), to_expolygons(bottom));
                        Surfaces    grown_bottom;
                        // EdgeSlicer: also grow stBottomOverSupport (bottoms that land on support when
                        // Over-support surfaces is on). Upstream only has stBottomBridge / stBottom; those
                        // ledges are retyped here before expansion, so leaving them out would skip the
                        // case this setting is for.
                        for (const SurfaceType type : { stBottomBridge, stBottom, stBottomOverSupport }) {
                            ExPolygons seeds;
                            for (const Surface &surface : bottom)
                                if (surface.surface_type == type && ! opening_ex(ExPolygons{ surface.expolygon }, min_bottom).empty())
                                    seeds.emplace_back(surface.expolygon);
                            if (seeds.empty())
                                continue;
                            ExPolygons grown = diff_ex(expand_surfaces_by_island(union_ex(seeds), layerm_slices_surfaces, scale_(bottom_expansion),
                                                                                 wall_band_of(region_config.only_one_wall_bottom.value),
                                                                                 scale_(region_config.bottom_surface_expansion_margin.value), min_bottom,
                                                                                 region_config.bottom_surface_expansion_direction.value),
                                                       claimed);
                            if (grown.empty())
                                continue;
                            claimed = union_ex(claimed, grown);
                            surfaces_append(grown_bottom, std::move(grown), type);
                        }
                        append(bottom, std::move(grown_bottom));
                    }

                    // ORCA: Grow the top surfaces by top_surface_expansion, so the top solid infill also covers the
                    // material left by features rising from the middle of a top surface (filling the holes and
                    // joining the tops, so the features rest on solid infill). The original top is unioned back in
                    // and bottom surfaces are never claimed, so this can only add area.
                    const double top_expansion = region_config.top_surface_expansion.value;
                    // Nothing to expand without a top fill: a 0% top surface density leaves the top layer with
                    // walls only, and zero top shell layers retypes it as internal in prepare_fill_surfaces().
                    if (top_expansion > 0. && region_config.top_shell_layers.value > 0 &&
                        region_config.top_surface_density.value > 0. && ! top.empty()) {
                        const ExPolygons T = union_ex(to_expolygons(top));
                        // minimum real top to act on: ignore anything thinner than ~2 top-infill lines
                        const ExPolygons grown = expand_surfaces_by_island(T, layerm_slices_surfaces, scale_(top_expansion),
                                                                           wall_band_of(region_config.only_one_wall_top.value),
                                                                           scale_(region_config.top_surface_expansion_margin.value),
                                                                           float(layerm->flow(frTopSolidInfill).scaled_width()),
                                                                           region_config.top_surface_expansion_direction.value);
                        ExPolygons new_top = diff_ex(union_ex(T, grown), to_expolygons(bottom));
                        top.clear();
                        surfaces_append(top, std::move(new_top), stTop);
                    }

                    // "No top layers" paint: no top surface there, so nothing that is made for one.
                    if (! layer->open_tops.empty() && ! top.empty()) {
                        ExPolygons kept = layer->without_open_tops(union_ex(to_expolygons(top)), float(layerm->flow(frTopSolidInfill).scaled_width()), offset);
                        top.clear();
                        surfaces_append(top, std::move(kept), stTop);
                    }

        #ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    {
                        static int iRun = 0;
                        std::vector<std::pair<Slic3r::ExPolygons, SVG::ExPolygonAttributes>> expolygons_with_attributes;
                        expolygons_with_attributes.emplace_back(std::make_pair(union_ex(top),                           SVG::ExPolygonAttributes("green")));
                        expolygons_with_attributes.emplace_back(std::make_pair(union_ex(bottom),                        SVG::ExPolygonAttributes("brown")));
                        expolygons_with_attributes.emplace_back(std::make_pair(to_expolygons(layerm->slices.surfaces),  SVG::ExPolygonAttributes("black")));
                        SVG::export_expolygons(debug_out_path("1_detect_surfaces_type_%d_region%d-layer_%f.svg", iRun ++, region_id, layer->print_z).c_str(), expolygons_with_attributes);
                    }
        #endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                    // save surfaces to layer
                    Surfaces &surfaces_out = interface_shells ? surfaces_new[idx_layer] : layerm->slices.surfaces;
                    Surfaces  surfaces_backup;
                    if (! interface_shells) {
                        surfaces_backup = std::move(surfaces_out);
                        surfaces_out.clear();
                    }
                    //const Surfaces &surfaces_prev = interface_shells ? layerm->slices.surfaces : surfaces_backup;
                    const ExPolygons& surfaces_prev_expolys = interface_shells ? layerm_slices_surfaces : to_expolygons(surfaces_backup);

                    // find internal surfaces (difference between top/bottom surfaces and others)
                    {
                        Polygons topbottom = to_polygons(top);
                        polygons_append(topbottom, to_polygons(bottom));
                        surfaces_append(surfaces_out, diff_ex(surfaces_prev_expolys, topbottom), stInternal);
                    }

                    surfaces_append(surfaces_out, std::move(top));
                    surfaces_append(surfaces_out, std::move(bottom));

        //            Slic3r::debugf "  layer %d has %d bottom, %d top and %d internal surfaces\n",
        //                $layerm->layer->id, scalar(@bottom), scalar(@top), scalar(@internal) if $Slic3r::debug;

        #ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    layerm->export_region_slices_to_svg_debug("detect_surfaces_type-final");
        #endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                }
            }
        ); // for each layer of a region
        m_print->throw_if_canceled();

        if (interface_shells) {
            // Move surfaces_new to layerm->slices.surfaces
            for (size_t idx_layer = 0; idx_layer < num_layers; ++ idx_layer)
                m_layers[idx_layer]->m_regions[region_id]->slices.surfaces = std::move(surfaces_new[idx_layer]);
        }

        if (spiral_mode) {
        	if (num_layers > 1)
	        	// Turn the last bottom layer infill to a top infill, so it will be extruded with a proper pattern.
	        	m_layers[num_layers - 1]->m_regions[region_id]->slices.set_type(stTop);
	        for (size_t i = num_layers; i < m_layers.size(); ++ i)
	        	m_layers[i]->m_regions[region_id]->slices.set_type(stInternal);
        }
        
        // ==================================================================================================
        // === ORCA: Create a SECOND bridge layer above the first bridge layer. =============================
        // === ORCA: Surface is flagged as a new surface type called stInternalAfterExternalBridge ==================
        // === Algorithm only considers stInternal surfaces for re-classification, leaving stTop unaffected =
        // ==================================================================================================
        // Only iterate to the second-to-last layer, since we look at layer i+1.
        if( (this->config().enable_extra_bridge_layer.value == eblApplyToAll) || (this->config().enable_extra_bridge_layer.value == eblExternalBridgeOnly)){
            const size_t last = (m_layers.empty() ? 0 : m_layers.size() - 1);
            // Iteration i reads layer i and rewrites layer i+1, so rewriting in place raced with iteration i+1 reading
            // the same vector on another thread. The rewritten layers go to this buffer and are swapped in after the
            // loop. Nothing a rewrite reads can change under it: it only splits stInternal surfaces and passes every
            // stBottomBridge surface through untouched, so this is what a serial run produces.
            std::vector<std::optional<Surfaces>> rewritten(m_layers.size());
            tbb::parallel_for( tbb::blocked_range<size_t>(0, last), [this, region_id, &rewritten](const tbb::blocked_range<size_t> &range) {
                for (size_t i = range.begin(); i < range.end(); ++i) {
                    m_print->throw_if_canceled();
                    
                    // Step 1: Find bridge polygons
                    // Current layer (i): Search for stBottomBridge polygons.
                    const Surfaces &bot_surfs = m_layers[i]->m_regions[region_id]->slices.surfaces;
                    // Next layer (i+1): The layer where stInternal polygons may be re-classified.
                    const Surfaces &top_surfs = m_layers[i + 1]->m_regions[region_id]->slices.surfaces;
                    
                    // Step 2: Collect the bridge polygons in the current layer region
                    Polygons polygons_bridge;
                    for (const Surface &sbot : bot_surfs) {
                        if (sbot.surface_type == stBottomBridge) {
                            polygons_append(polygons_bridge, to_polygons(sbot));
                        }
                    }
                    
                    // Step 3: Early termination of loop if no meaningfull bridge found
                    // No bridge polygons found, continue to the next layer
                    if (polygons_bridge.empty())
                        continue;
                    
                    // Step 4: Bottom bridge polygons found - scan and create layer+1 bridge polygon
                    Surfaces new_surfaces;
                    new_surfaces.reserve(top_surfs.size());
                    
                    //filtering parameters here. Filter bridges that are less than 2x external walls and 2xN internal perimeters wide.
                    LayerRegion *layerm = m_layers[i]->m_regions[region_id];
                    int number_of_internal_walls = std::max(0, layerm->m_region->config().wall_loops - 1); // number of internal walls, clamped to a minimum of 0 as a safety precaution
                    float        offset_distance = layerm->flow(frExternalPerimeter).scaled_width() // shrink down by external perimeter width (effectively filtering out 2x external perimeters wide bridges)
                                                    + ((layerm->flow(frPerimeter).scaled_width()) * number_of_internal_walls); // shrink down by number of external walls * width of them, effectively filtering out 2x internal perimeter wide bridges
                    // The reason for doing the above filtering is that in pure bridges, the walls are always printed separately as overhang walls. Here we care about the bridge infill which is distinct and is the remainder
                    // of the bridge area minus the perimeter width on both sides of the bridge itself.
                    // This would also skip generation of very short dual bridge layers (that are shorter than N perimeters), but these are unecessary as the bridge distance is
                    // We could reduce this slightly to account for innacurcies in the clipping operation.
                    // TODO: Monitor GitHub issues to check whether second bridge layers are ommited where they should be generated. If yes, reduce the filtering distance

                    // ORCA: Same-layer-top guard.
                    //
                    // Collect every stTop polygon present at layer i+1 (this region) and
                    // expand it by the same `offset_distance` used by the bridge filter
                    // above. Note that `offset_distance` here is the full wall-band
                    // distance for the region (external wall width + all configured
                    // internal wall widths, i.e. external + (wall_loops - 1) × internal),
                    // not a single perimeter width. Any candidate second-bridge area that
                    // falls under this expanded mask will be subtracted out below.
                    //
                    // Why this exists: detect_surfaces_type() classifies a layer's "top"
                    // surfaces as the geometry that is not covered by the layer above. Those
                    // stTop regions often have small stInternal islands embedded in them.
                    // The pre-existing wall-band filter (shrink_ex/offset_ex by
                    // offset_distance) is supposed to throw those tiny islands away, but
                    // its result is sensitive to Clipper's floating-point order of
                    // operations: on macOS ARM the filter eats them, on Windows/Intel it
                    // doesn't. Visible bridges then show up scattered across the printed
                    // top surface.
                    //
                    // Expanding stTop by offset_distance and subtracting it from the
                    // overlap makes the decision platform-independent: an island fully
                    // surrounded by stTop disappears regardless of which Clipper happens
                    // to be doing the math, while large stInternal regions away from the
                    // top survive intact (the expansion only nibbles the wall-band depth
                    // inward).
                    //
                    // Keep ExPolygons throughout so that any holes inside an stTop surface
                    // are offset with the correct sign (positive offset shrinks holes /
                    // grows the solid region). Using Polygons + expand() would treat the
                    // contour and each hole as independent polygons and could distort the
                    // mask.
                    ExPolygons same_layer_top_expanded;
                    {
                        ExPolygons same_layer_top;
                        for (const Surface &s : top_surfs) {
                            if (s.surface_type == stTop)
                                same_layer_top.push_back(s.expolygon);
                        }
                        if (! same_layer_top.empty())
                            same_layer_top_expanded = offset_ex(same_layer_top, offset_distance);
                    }

                    // For each surface in the layer above
                    for (const Surface &s_up : top_surfs) {
                        // Only reclassify stInternal polygons (i.e. what will become later solid and sparse infill)
                        // Leave the rest unaffected
                        if (s_up.surface_type != stInternal) {
                            new_surfaces.push_back(s_up); // do not modify them
                            continue; // continue to the next surface
                        }
                        // Identify stInternal polygons that overlap with the bridging polygons on the layer underneath.
                        Polygons p_up = to_polygons(s_up);
                        ExPolygons overlap   = intersection_ex(p_up, polygons_bridge , ApplySafetyOffset::Yes);
                        // Filter out the resulting candidate bridges based on size. First perform a shrink operation...
                        // ...followed by an expand operation to bring them back to the original size (positive offset)
                        overlap = offset_ex(shrink_ex(overlap, offset_distance), offset_distance);

                        // ORCA: subtract the expanded same-layer stTop mask (see comment above
                        // the mask construction). Drops stInternal islands fully surrounded by
                        // stTop at i+1 without affecting bridges that lie away from the top.
                        if (! same_layer_top_expanded.empty() && ! overlap.empty())
                            overlap = diff_ex(overlap, same_layer_top_expanded, ApplySafetyOffset::Yes);

                        // Now subtract the filtered new bridge layer from the remaining internal surfaces to create the new internal surface
                        ExPolygons remainder = diff_ex(p_up, overlap, ApplySafetyOffset::Yes);

                        // Remainder stays as stInternal
                        ExPolygons unified_remainder = union_safety_offset_ex(remainder);
                        for (auto &ex_remainder : unified_remainder) {
                            Surface s(stInternal, ex_remainder);
                            new_surfaces.push_back(std::move(s));
                        }
                        // Overlap portion becomes the new polygon type - stInternalAfterExternalBridge
                        ExPolygons unified_overlap = union_safety_offset_ex(overlap);
                        for (auto &ex_overlap : unified_overlap) {
                            Surface s(stInternalAfterExternalBridge, ex_overlap);
                            new_surfaces.push_back(std::move(s));
                        }
                    }
                    rewritten[i + 1] = std::move(new_surfaces);
                }
            }
            );
            for (size_t i = 0; i < m_layers.size(); ++i)
                if (rewritten[i])
                    m_layers[i]->m_regions[region_id]->slices.surfaces = std::move(*rewritten[i]);
            // ==============================================================================================================
            // === ORCA: Interim workaround - for now the new stInternalAfterExternalBridge surfaace is re-classified  ==============
            // === back to a bottom bridge. As a starting point, this improves bridging reliability as it extrudes ==========
            // === two external bridge layers. However, TODO: Implement a new surface type throughout the codebase ==========
            // ==============================================================================================================
            for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
                tbb::parallel_for( tbb::blocked_range<size_t>(0, m_layers.size()), [this, region_id](const tbb::blocked_range<size_t> &range) {
                    for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++idx_layer) {
                        Surfaces &surfs = m_layers[idx_layer]->m_regions[region_id]->slices.surfaces;
                        for (Surface &s : surfs) {
                            if (s.surface_type == stInternalAfterExternalBridge) {
                                s.surface_type = stBottomBridge;
                            }
                        }
                    }
                }
              );
            }
        }
        // ==============================================================================================================
        // === ORCA: End of second external bridge layer changes  =======================================================
        // ==============================================================================================================
        
        BOOST_LOG_TRIVIAL(debug) << "Detecting solid surfaces for region " << region_id << " - clipping in parallel - start";
        // Fill in layerm->fill_surfaces by trimming the layerm->slices by the cummulative layerm->fill_surfaces.
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0, m_layers.size()),
            [this, region_id](const tbb::blocked_range<size_t>& range) {
                for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++ idx_layer) {
                    m_print->throw_if_canceled();
                    LayerRegion *layerm = m_layers[idx_layer]->m_regions[region_id];
                    layerm->slices_to_fill_surfaces_clipped();
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    layerm->export_region_fill_surfaces_to_svg_debug("1_detect_surfaces_type-final");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                } // for each layer of a region
            });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Detecting solid surfaces for region " << region_id << " - clipping in parallel - end";
    } // for each this->print->region_count

    // Mark the object to have the region slices classified (typed, which also means they are split based on whether they are supported, bridging, top layers etc.)
    m_typed_slices = true;
}

void PrintObject::process_external_surfaces()
{
    BOOST_LOG_TRIVIAL(info) << "Processing external surfaces..." << log_memory_info();

    // Cached surfaces covered by some extrusion, defining regions, over which the from the surfaces one layer higher are allowed to expand.
    std::vector<Polygons> surfaces_covered;
    // Is there any printing region, that has zero infill? If so, then we don't want the expansion to be performed over the complete voids, but only
    // over voids, which are supported by the layer below.
    bool 				  has_voids = false;
	for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id)
		if (this->printing_region(region_id).config().sparse_infill_density == 0) {
			has_voids = true;
			break;
		}
	if (has_voids && m_layers.size() > 1) {
	    // All but stInternal fill surfaces will get expanded and possibly trimmed.
	    std::vector<unsigned char> layer_expansions_and_voids(m_layers.size(), false);
	    for (size_t layer_idx = 1; layer_idx < m_layers.size(); ++ layer_idx) {
	    	const Layer *layer = m_layers[layer_idx];
	    	bool expansions = false;
	    	bool voids      = false;
	    	for (const LayerRegion *layerm : layer->regions()) {
	    		for (const Surface &surface : layerm->fill_surfaces.surfaces) {
	    			if (surface.surface_type == stInternal)
	    				voids = true;
	    			else
	    				expansions = true;
	    			if (voids && expansions) {
	    				layer_expansions_and_voids[layer_idx] = true;
	    				goto end;
	    			}
	    		}
	    	}
		end:;
		}
	    BOOST_LOG_TRIVIAL(debug) << "Collecting surfaces covered with extrusions in parallel - start";
	    surfaces_covered.resize(m_layers.size() - 1, Polygons());
    	auto unsupported_width = - float(scale_(0.3 * EXTERNAL_INFILL_MARGIN));
	    tbb::parallel_for(
	        tbb::blocked_range<size_t>(0, m_layers.size() - 1),
	        [this, &surfaces_covered, &layer_expansions_and_voids, unsupported_width](const tbb::blocked_range<size_t>& range) {
	            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx)
	            	if (layer_expansions_and_voids[layer_idx + 1]) {
                        // Layer above is partially filled with solid infill (top, bottom, bridging...),
                        // while some sparse inill regions are empty (0% infill).
		                m_print->throw_if_canceled();
		                Polygons voids;
		                for (const LayerRegion *layerm : m_layers[layer_idx]->regions()) {
		                	if (layerm->region().config().sparse_infill_density.value == 0.)
		                		for (const Surface &surface : layerm->fill_surfaces.surfaces)
		                			// Shrink the holes, let the layer above expand slightly inside the unsupported areas.
		                			polygons_append(voids, offset(surface.expolygon, unsupported_width));
		                }
		                surfaces_covered[layer_idx] = diff(m_layers[layer_idx]->lslices, voids);
	            	}
	        }
	    );
	    m_print->throw_if_canceled();
	    BOOST_LOG_TRIVIAL(debug) << "Collecting surfaces covered with extrusions in parallel - end";
	}

    // Edge: in an object of several regions, the area of each layer that is in no region's fill area and under no wall.
    // Taken once per layer before any region is processed. It is built from the walls and the fill areas, which
    // make_perimeters() finished and nothing below writes, so the result does not depend on the order of the regions.
    // Gap fill does not count: a top cut along a strip of it falls into blocks whose lines miss their corners.
    std::vector<ExPolygons> unowned_areas(m_layers.size());
    if (this->num_printing_regions() > 1) {
        tbb::parallel_for(size_t(0), m_layers.size(), [this, &unowned_areas](size_t layer_idx) {
            m_print->throw_if_canceled();
            const Layer &layer = *m_layers[layer_idx];
            // Only external surfaces are expanded and closed.
            if (std::none_of(layer.regions().begin(), layer.regions().end(), [](const LayerRegion *layerm) {
                    return std::any_of(layerm->fill_surfaces.surfaces.begin(), layerm->fill_surfaces.surfaces.end(),
                                       [](const Surface &surface) { return surface.is_external(); });
                }))
                return;
            Polygons occupied;
            for (const LayerRegion *layerm : layer.regions()) {
                polygons_append(occupied, to_polygons(layerm->fill_expolygons));
                layerm->perimeters.polygons_covered_by_width(occupied, 0.f);
            }
            unowned_areas[layer_idx] = diff_ex(layer.lslices, union_(occupied));
        });
        m_print->throw_if_canceled();
    }

	for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        BOOST_LOG_TRIVIAL(debug) << "Processing external surfaces for region " << region_id << " in parallel - start";
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0, m_layers.size()),
            [this, &surfaces_covered, &unowned_areas, region_id](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
                    m_print->throw_if_canceled();
                    // BOOST_LOG_TRIVIAL(trace) << "Processing external surface, layer" << m_layers[layer_idx]->print_z;
                    m_layers[layer_idx]->get_region(int(region_id))->process_external_surfaces(
                        // lower layer
                    	(layer_idx == 0) ? nullptr : m_layers[layer_idx - 1],
                        // lower layer polygons with density > 0%
                    	(layer_idx == 0 || surfaces_covered.empty() || surfaces_covered[layer_idx - 1].empty()) ? nullptr : &surfaces_covered[layer_idx - 1],
                        unowned_areas[layer_idx]);
                }
            }
        );
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Processing external surfaces for region " << region_id << " in parallel - end";
    }
}

void PrintObject::discover_vertical_shells()
{
    PROFILE_FUNC();

    BOOST_LOG_TRIVIAL(info) << "Discovering vertical shells..." << log_memory_info();

    struct DiscoverVerticalShellsCacheEntry
    {
        // Collected polygons, offsetted
        Polygons    top_surfaces;
        // Tops of regions without top shell layers, only collected when the shells of all regions are planned as one.
        Polygons    open_tops;
        Polygons    bottom_surfaces;
        Polygons    holes;
    };
    const size_t num_layers = this->print()->config().spiral_mode.value ? this->spiral_vase_bottom_layers(this->printing_region(0).config()) : m_layers.size();
    std::vector<DiscoverVerticalShellsCacheEntry> cache_top_botom_regions(num_layers, DiscoverVerticalShellsCacheEntry());
    // Paint Depth Stage 2 (Task 3 item 1): mirror detect_surfaces_type()'s effective
    // interface_shells value (see PrintObject::has_bounded_paint_depth()) so vertical shell
    // thickness is computed per-region (not merged across the whole object) whenever a color
    // Z-interface needs its own solid skin. Follow-up (item 1): same paint_depth_solid_
    // interfaces gate as detect_surfaces_type(), so the two stay consistent.
    bool top_bottom_surfaces_all_regions = this->num_printing_regions() > 1 && ! (m_config.interface_shells.value ||
        (this->has_bounded_paint_depth() && m_config.paint_depth_solid_interfaces.value));
//    static constexpr const float top_bottom_expansion_coeff = 1.05f;
    // Just a tiny fraction of an infill extrusion width to merge neighbor regions reliably.
    static constexpr const float top_bottom_expansion_coeff = 0.05f;
    if (top_bottom_surfaces_all_regions) {
        // This is a multi-material print and interface_shells are disabled, meaning that the vertical shell thickness
        // is calculated over all materials.
        // Is the "ensure vertical wall thickness" applicable to any region?
        bool has_extra_layers = false;
        for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
            const PrintRegionConfig &config = this->printing_region(region_id).config();
            if (config.ensure_vertical_shell_thickness.value == evstAll) {
                has_extra_layers = true;
                break;
            }
        }
        if (! has_extra_layers)
            // The "ensure vertical wall thickness" feature is not applicable to any of the regions. Quit.
            return;
        BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells in parallel - start : cache top / bottom";
        //FIXME Improve the heuristics for a grain size.
        size_t grain_size = std::max(num_layers / 16, size_t(1));
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0, num_layers, grain_size),
            [this, &cache_top_botom_regions](const tbb::blocked_range<size_t>& range) {
                const std::initializer_list<SurfaceType> surfaces_bottom { stBottom, stBottomBridge, stBottomOverSupport };
                const size_t num_regions = this->num_printing_regions();
                for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++ idx_layer) {
                    m_print->throw_if_canceled();
                    const Layer                      &layer = *m_layers[idx_layer];
                    DiscoverVerticalShellsCacheEntry &cache = cache_top_botom_regions[idx_layer];
                    // Simulate single set of perimeters over all merged regions.
                    float                             perimeter_offset = 0.f;
                    float                             perimeter_min_spacing = FLT_MAX;
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    static size_t debug_idx = 0;
                    ++ debug_idx;
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                    for (size_t region_id = 0; region_id < num_regions; ++ region_id) {
                        LayerRegion &layerm               = *layer.m_regions[region_id];
                        float        top_bottom_expansion = float(layerm.flow(frSolidInfill).scaled_spacing()) * top_bottom_expansion_coeff;
                        // Top surfaces. A region without top shell layers has an open top: the regions below it build no shell for it.
                        append(layerm.region().config().top_shell_layers.value > 0 ? cache.top_surfaces : cache.open_tops,
                               offset(layerm.slices.filter_by_type(stTop), top_bottom_expansion));
//                        append(cache.top_surfaces, offset(layerm.fill_surfaces.filter_by_type(stTop), top_bottom_expansion));
                        // Bottom surfaces.
                        append(cache.bottom_surfaces, offset(layerm.slices.filter_by_types(surfaces_bottom), top_bottom_expansion));
//                        append(cache.bottom_surfaces, offset(layerm.fill_surfaces.filter_by_types(surfaces_bottom), top_bottom_expansion));
                        // Calculate the maximum perimeter offset as if the slice was extruded with a single extruder only.
                        // First find the maxium number of perimeters per region slice.
                        unsigned int perimeters = 0;
                        for (Surface &s : layerm.slices.surfaces)
                            perimeters = std::max<unsigned int>(perimeters, s.extra_perimeters);
                        perimeters += layerm.region().config().wall_loops.value;
                        // Then calculate the infill offset.
                        if (perimeters > 0) {
                            Flow extflow = layerm.flow(frExternalPerimeter);
                            Flow flow    = layerm.flow(frPerimeter);
                            perimeter_offset = std::max(perimeter_offset,
                                0.5f * float(extflow.scaled_width() + extflow.scaled_spacing()) + (float(perimeters) - 1.f) * flow.scaled_spacing());
                            perimeter_min_spacing = std::min(perimeter_min_spacing, float(std::min(extflow.scaled_spacing(), flow.scaled_spacing())));
                        }
                        polygons_append(cache.holes, to_polygons(layerm.fill_expolygons));
                    }
                    // Save some computing time by reducing the number of polygons.
                    cache.top_surfaces    = union_(cache.top_surfaces);
                    cache.bottom_surfaces = union_(cache.bottom_surfaces);
                    // For a multi-material print, simulate perimeter / infill split as if only a single extruder has been used for the whole print.
                    if (perimeter_offset > 0.) {
                        // The layer.lslices are forced to merge by expanding them first.
                        polygons_append(cache.holes, offset2(layer.lslices, 0.3f * perimeter_min_spacing, - perimeter_offset - 0.3f * perimeter_min_spacing));
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                        {
                            Slic3r::SVG svg(debug_out_path("discover_vertical_shells-extra-holes-%d.svg", debug_idx), get_extents(layer.lslices));
                            svg.draw(layer.lslices, "blue");
                            svg.draw(union_ex(cache.holes), "red");
                            svg.draw_outline(union_ex(cache.holes), "black", "blue", scale_(0.05));
                            svg.Close();
                        }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                    }
                    cache.holes = union_(cache.holes);
                }
            });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells in parallel - end : cache top / bottom";
    }

    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
        const PrintRegion &region = this->printing_region(region_id);
        if (region.config().ensure_vertical_shell_thickness.value != evstAll )
            // This region will be handled by discover_horizontal_shells().
            continue;

        //FIXME Improve the heuristics for a grain size.
        size_t grain_size = std::max(num_layers / 16, size_t(1));

        if (! top_bottom_surfaces_all_regions) {
            // This is either a single material print, or a multi-material print and interface_shells are enabled, meaning that the vertical shell thickness
            // is calculated over a single material.
            BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells for region " << region_id << " in parallel - start : cache top / bottom";
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0, num_layers, grain_size),
                [this, region_id, &cache_top_botom_regions](const tbb::blocked_range<size_t>& range) {
                    const std::initializer_list<SurfaceType> surfaces_bottom { stBottom, stBottomBridge, stBottomOverSupport };
                    for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++ idx_layer) {
                        m_print->throw_if_canceled();
                        Layer       &layer                = *m_layers[idx_layer];
                        LayerRegion &layerm               = *layer.m_regions[region_id];
                        float        top_bottom_expansion = float(layerm.flow(frSolidInfill).scaled_spacing()) * top_bottom_expansion_coeff;
                        // Top surfaces.
                        auto &cache = cache_top_botom_regions[idx_layer];
                        cache.top_surfaces = offset(layerm.slices.filter_by_type(stTop), top_bottom_expansion);
//                        append(cache.top_surfaces, offset(layerm.fill_surfaces.filter_by_type(stTop), top_bottom_expansion));
                        // Bottom surfaces.
                        cache.bottom_surfaces = offset(layerm.slices.filter_by_types(surfaces_bottom), top_bottom_expansion);
//                        append(cache.bottom_surfaces, offset(layerm.fill_surfaces.filter_by_types(surfaces_bottom), top_bottom_expansion));
                        // Holes over all regions. Only collect them once, they are valid for all region_id iterations.
                        if (cache.holes.empty()) {
                            for (size_t region_id = 0; region_id < layer.regions().size(); ++ region_id)
                                polygons_append(cache.holes, to_polygons(layer.regions()[region_id]->fill_expolygons));
                        }
                    }
                });
            m_print->throw_if_canceled();
            BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells for region " << region_id << " in parallel - end : cache top / bottom";
        }

        BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells for region " << region_id << " in parallel - start : ensure vertical wall thickness";
        grain_size = 1;
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0, num_layers, grain_size),
            [this, region_id, &cache_top_botom_regions]
            (const tbb::blocked_range<size_t>& range) {
                // printf("discover_vertical_shells from %d to %d\n", range.begin(), range.end());
                for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++ idx_layer) {
                    m_print->throw_if_canceled();
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
        			static size_t debug_idx = 0;
        			++ debug_idx;
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                    Layer       	        *layer          = m_layers[idx_layer];
                    LayerRegion 	        *layerm         = layer->m_regions[region_id];
                    const PrintRegionConfig &region_config  = layerm->region().config();

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    layerm->export_region_slices_to_svg_debug("3_discover_vertical_shells-initial");
                    layerm->export_region_fill_surfaces_to_svg_debug("3_discover_vertical_shells-initial");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                    Flow         solid_infill_flow   = layerm->flow(frSolidInfill);
                    coord_t      infill_line_spacing = solid_infill_flow.scaled_spacing(); 
                    // Find a union of perimeters below / above this surface to guarantee a minimum shell thickness.
                    Polygons shell;
                    Polygons holes;
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    ExPolygons shell_ex;
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                    float min_perimeter_infill_spacing = float(infill_line_spacing) * 1.05f;
#if 0
// #ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    {
        				Slic3r::SVG svg_cummulative(debug_out_path("discover_vertical_shells-perimeters-before-union-run%d.svg", debug_idx), this->bounding_box());
                        for (int n = (int)idx_layer - n_extra_bottom_layers; n <= (int)idx_layer + n_extra_top_layers; ++ n) {
                            if (n < 0 || n >= (int)m_layers.size())
                                continue;
                            ExPolygons &expolys = m_layers[n]->perimeter_expolygons;
                            for (size_t i = 0; i < expolys.size(); ++ i) {
        						Slic3r::SVG svg(debug_out_path("discover_vertical_shells-perimeters-before-union-run%d-layer%d-expoly%d.svg", debug_idx, n, i), get_extents(expolys[i]));
                                svg.draw(expolys[i]);
                                svg.draw_outline(expolys[i].contour, "black", scale_(0.05));
                                svg.draw_outline(expolys[i].holes, "blue", scale_(0.05));
                                svg.Close();

                                svg_cummulative.draw(expolys[i]);
                                svg_cummulative.draw_outline(expolys[i].contour, "black", scale_(0.05));
                                svg_cummulative.draw_outline(expolys[i].holes, "blue", scale_(0.05));
                            }
                        }
                    }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
			        polygons_append(holes, cache_top_botom_regions[idx_layer].holes);
                    auto combine_holes = [&holes](const Polygons &holes2) {
                        if (holes.empty() || holes2.empty())
                            holes.clear();
                        else
                            holes = intersection(holes, holes2);
                    };
                    auto combine_shells = [&shell](const Polygons &shells2) {
                        if (shell.empty())
                            shell = std::move(shells2);
                        else if (! shells2.empty()) {
                            polygons_append(shell, shells2);
                            // Running the union_ using the Clipper library piece by piece is cheaper 
                            // than running the union_ all at once.
                            shell = union_(shell);
                        }
                    };
                    static constexpr const bool one_more_layer_below_top_bottom_surfaces = false;
			        if (int n_top_layers = region_config.top_shell_layers.value; n_top_layers > 0) {
                        // Gather top regions projected to this layer.
                        coordf_t print_z = layer->print_z;
                        int i = int(idx_layer) + 1;
                        int itop = int(idx_layer) + n_top_layers;
                        bool at_least_one_top_projected = false;
                        Polygons open_tops;
	                    for (; i < int(cache_top_botom_regions.size()) &&
	                         (i < itop || m_layers[i]->print_z - print_z < region_config.top_shell_thickness - EPSILON);
	                        ++ i) {
                            at_least_one_top_projected = true;
	                        const DiscoverVerticalShellsCacheEntry &cache = cache_top_botom_regions[i];
                            // What ends below this layer in an open top is not missing here: it needs no shell.
                            polygons_append(open_tops, to_polygons(m_layers[i - 1]->open_tops_made));
                            polygons_append(open_tops, cache_top_botom_regions[i - 1].open_tops);
                            combine_holes(open_tops.empty() ? cache.holes : union_(cache.holes, open_tops));
                            combine_shells(cache.top_surfaces);
	                    }
                        if (!at_least_one_top_projected && i < int(cache_top_botom_regions.size())) {
                            // Lets consider this a special case - with only 1 top solid and minimal shell thickness settings, the
                            // boundaries of solid layers are not anchored over/under perimeters, so lets fix it by adding at least one
                            // perimeter width of area
                            Polygons anchor_area = intersection(expand(cache_top_botom_regions[idx_layer].top_surfaces,
                                                                       layerm->flow(frExternalPerimeter).scaled_spacing()),
                                                                to_polygons(m_layers[i]->lslices));
                            combine_shells(anchor_area);
                        }

                        if (one_more_layer_below_top_bottom_surfaces)
                            if (i < int(cache_top_botom_regions.size()) &&
                                (i <= itop || m_layers[i]->bottom_z() - print_z < region_config.top_shell_thickness - EPSILON))
                                combine_holes(cache_top_botom_regions[i].holes);
	                }
	                if (int n_bottom_layers = region_config.bottom_shell_layers.value; n_bottom_layers > 0) {
                        // Gather bottom regions projected to this layer.
                        coordf_t bottom_z = layer->bottom_z();
                        int i = int(idx_layer) - 1;
                        int ibottom = int(idx_layer) - n_bottom_layers;
                        bool at_least_one_bottom_projected = false;
	                    for (; i >= 0 &&
	                         (i > ibottom || bottom_z - m_layers[i]->bottom_z() < region_config.bottom_shell_thickness - EPSILON);
	                        -- i) {
                                at_least_one_bottom_projected = true;
	                        const DiscoverVerticalShellsCacheEntry &cache = cache_top_botom_regions[i];
							combine_holes(cache.holes);
                            combine_shells(cache.bottom_surfaces);
	                    }

                        if (!at_least_one_bottom_projected && i >= 0) {
                            Polygons anchor_area = intersection(expand(cache_top_botom_regions[idx_layer].bottom_surfaces,
                                                                       layerm->flow(frExternalPerimeter).scaled_spacing()),
                                                                to_polygons(m_layers[i]->lslices));
                            combine_shells(anchor_area);
                        }

                        if (one_more_layer_below_top_bottom_surfaces)
                            if (i >= 0 &&
                                (i > ibottom || bottom_z - m_layers[i]->print_z < region_config.bottom_shell_thickness - EPSILON))
                                combine_holes(cache_top_botom_regions[i].holes);
	                }
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    {
        				Slic3r::SVG svg(debug_out_path("discover_vertical_shells-perimeters-before-union-%d.svg", debug_idx), get_extents(shell));
                        svg.draw(shell);
                        svg.draw_outline(shell, "black", scale_(0.05));
                        svg.Close(); 
                    }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
#if 0
//                    shell = union_(shell, true);
                    shell = union_(shell, false); 
#endif
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    shell_ex = union_safety_offset_ex(shell);
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                    //if (shell.empty())
                    //    continue;

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    {
                        Slic3r::SVG svg(debug_out_path("discover_vertical_shells-perimeters-after-union-%d.svg", debug_idx), get_extents(shell));
                        svg.draw(shell_ex);
                        svg.draw_outline(shell_ex, "black", "blue", scale_(0.05));
                        svg.Close();
                    }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    {
                        Slic3r::SVG svg(debug_out_path("discover_vertical_shells-internal-wshell-%d.svg", debug_idx), get_extents(shell));
                        svg.draw(layerm->fill_surfaces.filter_by_type(stInternal), "yellow", 0.5);
                        svg.draw_outline(layerm->fill_surfaces.filter_by_type(stInternal), "black", "blue", scale_(0.05));
                        svg.draw(shell_ex, "blue", 0.5);
                        svg.draw_outline(shell_ex, "black", "blue", scale_(0.05));
                        svg.Close();
                    }
                    {
                        Slic3r::SVG svg(debug_out_path("discover_vertical_shells-internalvoid-wshell-%d.svg", debug_idx), get_extents(shell));
                        svg.draw(layerm->fill_surfaces.filter_by_type(stInternalVoid), "yellow", 0.5);
                        svg.draw_outline(layerm->fill_surfaces.filter_by_type(stInternalVoid), "black", "blue", scale_(0.05));
                        svg.draw(shell_ex, "blue", 0.5);
                        svg.draw_outline(shell_ex, "black", "blue", scale_(0.05));
                        svg.Close();
                    }
                    {
                        Slic3r::SVG svg(debug_out_path("discover_vertical_shells-internalvoid-wshell-%d.svg", debug_idx), get_extents(shell));
                        svg.draw(layerm->fill_surfaces.filter_by_type(stInternalVoid), "yellow", 0.5);
                        svg.draw_outline(layerm->fill_surfaces.filter_by_type(stInternalVoid), "black", "blue", scale_(0.05));
                        svg.draw(shell_ex, "blue", 0.5);
                        svg.draw_outline(shell_ex, "black", "blue", scale_(0.05));
                        svg.Close();
                    }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                    // Trim the shells region by the internal & internal void surfaces.
                    const Polygons polygonsInternal = to_polygons(layerm->fill_surfaces.filter_by_types({ stInternal, stInternalVoid, stInternalSolid }));
                    shell = intersection(shell, polygonsInternal, ApplySafetyOffset::Yes);
                    polygons_append(shell, diff(polygonsInternal, holes));
                    if (shell.empty())
                        continue;

                    // Append the internal solids, so they will be merged with the new ones.
                    polygons_append(shell, to_polygons(layerm->fill_surfaces.filter_by_type(stInternalSolid)));

                    // These regions will be filled by a rectilinear full infill. Currently this type of infill
                    // only fills regions, which fit at least a single line. To avoid gaps in the sparse infill,
                    // make sure that this region does not contain parts narrower than the infill spacing width.
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    Polygons shell_before = shell;
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                    ExPolygons regularized_shell;
                    {
                        // Open to remove (filter out) regions narrower than a bit less than an infill extrusion line width.
                        // Such narrow regions are difficult to fill in with a gap fill algorithm (or Arachne), however they are most likely
                        // not needed for print stability / quality.
                        const float narrow_ensure_vertical_wall_thickness_region_radius = 0.5f * 0.65f * min_perimeter_infill_spacing;
                        // Then close gaps narrower than 1.2 * line width, such gaps are difficult to fill in with sparse infill,
                        // thus they will be merged into the solid infill.
                        const float narrow_sparse_infill_region_radius                  = 0.5f * 1.2f * min_perimeter_infill_spacing;
                        // Finally expand the infill a bit to remove tiny gaps between solid infill and the other regions.
                        const float tiny_overlap_radius                                 = 0.2f        * min_perimeter_infill_spacing;
                        regularized_shell = shrink_ex(offset2_ex(union_ex(shell),
                            // Open to remove (filter out) regions narrower than an infill extrusion line width.
                            -narrow_ensure_vertical_wall_thickness_region_radius,
                            // Then close gaps narrower than 1.2 * line width, such gaps are difficult to fill in with sparse infill.
                            narrow_ensure_vertical_wall_thickness_region_radius + narrow_sparse_infill_region_radius, jtSquare),
                            // Finally expand the infill a bit to remove tiny gaps between solid infill and the other regions.
                            narrow_sparse_infill_region_radius - tiny_overlap_radius, jtSquare);

                        Polygons object_volume;
                        Polygons internal_volume;
                        {
                            Polygons shrinked_bottom_slice = idx_layer > 0 ? to_polygons(m_layers[idx_layer - 1]->lslices) : Polygons{};
                            Polygons shrinked_upper_slice  = (idx_layer + 1) < m_layers.size() ?
                                                                 to_polygons(m_layers[idx_layer + 1]->lslices) :
                                                                 Polygons{};
                            object_volume = intersection(shrinked_bottom_slice, shrinked_upper_slice);
                            internal_volume = closing(polygonsInternal, SCALED_EPSILON);
                        }

                        // The regularization operation may cause scattered tiny drops on the smooth parts of the model, filter them out
                        // If the region checks both following conditions, it is removed:
                        //   1. the area is very small,
                        //      OR the area is quite small and it is fully wrapped in model (not visible)
                        //      the in-model condition is there due to small sloping surfaces, e.g. top of the hull of the benchy
                        //   2. the area does not fully cover an internal polygon
                        //         This is there mainly for a very thin parts, where the solid layers would be missing if the part area is quite small
                        regularized_shell.erase(std::remove_if(regularized_shell.begin(), regularized_shell.end(),
                                                               [&internal_volume, &min_perimeter_infill_spacing,
                                                                &object_volume](const ExPolygon &p) {
                                                                   return (p.area() < min_perimeter_infill_spacing * scaled(1.5) ||
                                                                           (p.area() < min_perimeter_infill_spacing * scaled(8.0) &&
                                                                            diff(to_polygons(p), object_volume).empty())) &&
                                                                          diff(internal_volume,
                                                                               expand(to_polygons(p), min_perimeter_infill_spacing))
                                                                                  .size() >= internal_volume.size();
                                                               }),
                                                regularized_shell.end());
                    }
                    if (regularized_shell.empty())
                        continue;

                    ExPolygons new_internal_solid = intersection_ex(polygonsInternal, regularized_shell);
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    {
                        Slic3r::SVG svg(debug_out_path("discover_vertical_shells-regularized-%d.svg", debug_idx), get_extents(shell_before));
                        // Source shell.
                        svg.draw(union_safety_offset_ex(shell_before));
                        // Shell trimmed to the internal surfaces.
                        svg.draw_outline(union_safety_offset_ex(shell), "black", "blue", scale_(0.05));
                        // Regularized infill region.
                        svg.draw_outline(new_internal_solid, "red", "magenta", scale_(0.05));
                        svg.Close();
                    }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                    // Trim the internal & internalvoid by the shell.
                    Slic3r::ExPolygons new_internal = diff_ex(layerm->fill_surfaces.filter_by_type(stInternal), regularized_shell);
                    Slic3r::ExPolygons new_internal_void = diff_ex(layerm->fill_surfaces.filter_by_type(stInternalVoid), regularized_shell);

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    {
                        SVG::export_expolygons(debug_out_path("discover_vertical_shells-new_internal-%d.svg", debug_idx), get_extents(shell), new_internal, "black", "blue", scale_(0.05));
        				SVG::export_expolygons(debug_out_path("discover_vertical_shells-new_internal_void-%d.svg", debug_idx), get_extents(shell), new_internal_void, "black", "blue", scale_(0.05));
        				SVG::export_expolygons(debug_out_path("discover_vertical_shells-new_internal_solid-%d.svg", debug_idx), get_extents(shell), new_internal_solid, "black", "blue", scale_(0.05));
                    }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                    // Assign resulting internal surfaces to layer.
                    layerm->fill_surfaces.keep_types({ stTop, stBottom, stBottomBridge, stBottomOverSupport });
                    layerm->fill_surfaces.append(new_internal,       stInternal);
                    layerm->fill_surfaces.append(new_internal_void,  stInternalVoid);
                    layerm->fill_surfaces.append(new_internal_solid, stInternalSolid);
                } // for each layer
            });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells for region " << region_id << " in parallel - end";

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
		for (size_t idx_layer = 0; idx_layer < m_layers.size(); ++idx_layer) {
			LayerRegion *layerm = m_layers[idx_layer]->get_region(region_id);
			layerm->export_region_slices_to_svg_debug("3_discover_vertical_shells-final");
			layerm->export_region_fill_surfaces_to_svg_debug("3_discover_vertical_shells-final");
		}
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
    } // for each region
} // void PrintObject::discover_vertical_shells()

// #define DEBUG_BRIDGE_OVER_INFILL
#ifdef DEBUG_BRIDGE_OVER_INFILL
template<typename T> void debug_draw(std::string name, const T& a, const T& b, const T& c, const T& d)
{
        std::vector<std::string> colors = {"red", "green", "blue", "orange"};
    BoundingBox              bbox   = get_extents(a);
    bbox.merge(get_extents(b));
    bbox.merge(get_extents(c));
    bbox.merge(get_extents(d));
    bbox.offset(scale_(1.));
    ::Slic3r::SVG svg(debug_out_path(name.c_str()).c_str(), bbox);   
    svg.draw(a, colors[0], scale_(0.3));
    svg.draw(b, colors[1], scale_(0.23));
    svg.draw(c, colors[2], scale_(0.16));
    svg.draw(d, colors[3], scale_(0.10));
    svg.Close();
}
#endif

// Whether a fill surface of the layer with the given id prints at full density, by the density Fill.cpp gives its type, once
// bridge_over_infill() and combine_infill() have run.
static bool prints_dense(const Surface &surface, const PrintRegionConfig &region_config, const PrintObjectConfig &object_config, size_t layer_id)
{
    switch (surface.surface_type) {
    case stInternal: return region_config.sparse_infill_density.value == 100;
    case stTop: return region_config.top_surface_density.value == 100;
    case stBottom: return region_config.bottom_surface_density.value == 100;
    case stBottomOverSupport: return region_config.bottom_surface_density.value == 100;
    case stBottomBridge: return region_config.bridge_density.value == 100;
    case stInternalSolid:
        // Elephant foot compensation thins it on the layers just above the first (only with no raft, as Fill.cpp),
        // and combining infill leaves voids below the top layer of each group.
        if (region_config.infill_combination.value ||
            (object_config.raft_layers.value == 0 && object_config.elefant_foot_layers_density.value < 100 && layer_id > 0 &&
             layer_id <= size_t(std::max(object_config.elefant_foot_compensation_layers.value, 1))))
            return false;
        // Where it lies over sparse infill, bridge_over_infill() turns it into an internal bridge.
        [[fallthrough]];
    case stInternalBridge:
    case stSecondInternalBridge:
    case stInternalAfterExternalBridge:
        return region_config.bridge_density.value == 100 && object_config.internal_bridge_density.value == 100;
    default: return false;
    }
}

// Orca: Derive the fallback bridge direction from the supplied anchor geometry.
// Pattern-specific angle selection belongs at the call site, where the supporting
// layer and region are known; this helper must not override it with a base config angle.
double determine_bridging_angle(const Polygons &bridged_area, const Lines &anchors)
{
    AABBTreeLines::LinesDistancer<Line> lines_tree(anchors);

    std::map<double, int> counted_directions;
    for (const Polygon &p : bridged_area) {
        double acc_distance = 0;
        for (int point_idx = 0; point_idx < int(p.points.size()) - 1; ++point_idx) {
            Vec2d  start        = p.points[point_idx].cast<double>();
            Vec2d  next         = p.points[point_idx + 1].cast<double>();
            Vec2d  v            = next - start; // vector from next to current
            double dist_to_next = v.norm();
            acc_distance += dist_to_next;
            if (acc_distance > scaled(2.0)) {
                acc_distance = 0.0;
                v.normalize();
                int   lines_count = int(std::ceil(dist_to_next / scaled(2.0)));
                float step_size   = dist_to_next / lines_count;
                for (int i = 0; i < lines_count; ++i) {
                    Point a                   = (start + v * (i * step_size)).cast<coord_t>();
                    auto [distance, index, p] = lines_tree.distance_from_lines_extra<false>(a);
                    double angle = lines_tree.get_line(index).orientation();
                    if (angle > PI) {
                        angle -= PI;
                    }
                    angle += PI * 0.5;
                    counted_directions[angle]++;
                }
            }
        }
    }

    std::pair<double, int> best_dir{0, 0};
    // sliding window accumulation
    for (const auto &dir : counted_directions) {
        int    score_acc          = 0;
        double dir_acc            = 0;
        double window_start_angle = dir.first - PI * 0.1;
        double window_end_angle   = dir.first + PI * 0.1;
        for (auto dirs_window = counted_directions.lower_bound(window_start_angle);
             dirs_window != counted_directions.upper_bound(window_end_angle); dirs_window++) {
            dir_acc += dirs_window->first * dirs_window->second;
            score_acc += dirs_window->second;
        }
        // current span of directions is 0.5 PI to 1.5 PI (due to the aproach.). Edge values should also account for the
        //  opposite direction.
        if (window_start_angle < 0.5 * PI) {
            for (auto dirs_window = counted_directions.lower_bound(1.5 * PI - (0.5 * PI - window_start_angle));
                 dirs_window != counted_directions.end(); dirs_window++) {
                dir_acc += (dirs_window->first - PI) * dirs_window->second;
                score_acc += dirs_window->second;
            }
        }
        // A window reaching above the top of the span takes in the directions at the bottom of it, as for the window
        // reaching below the bottom just above. (Asked of window_start_angle, which never comes above 1.4 PI, and with
        // a bound of window_start_angle - 1.5 PI, this was never run, and votes near 1.5 PI were never pooled with
        // the votes near 0.5 PI they agree with.)
        if (window_end_angle > 1.5 * PI) {
            for (auto dirs_window = counted_directions.begin();
                 dirs_window != counted_directions.upper_bound(window_end_angle - PI); dirs_window++) {
                dir_acc += (dirs_window->first + PI) * dirs_window->second;
                score_acc += dirs_window->second;
            }
        }

        if (score_acc > best_dir.second) {
            best_dir = {dir_acc / score_acc, score_acc};
        }
    }
    double bridging_angle = best_dir.first;
    if (bridging_angle == 0) {
        bridging_angle = 0.001;
    }

    return bridging_angle;
}

// This method applies bridge flow to the first internal solid layer above sparse infill.
void PrintObject::bridge_over_infill()
{
    BOOST_LOG_TRIVIAL(info) << "Bridge over infill - Start" << log_memory_info();
    struct CandidateSurface
    {
        CandidateSurface(const Surface     *original_surface,
                         int                layer_index,
                         Polygons           new_polys,
                         const LayerRegion *region,
                         double             bridge_angle)
            : original_surface(original_surface)
            , layer_index(layer_index)
            , new_polys(new_polys)
            , region(region)
            , bridge_angle(bridge_angle)
        {}
        const Surface     *original_surface;
        int                layer_index;
        Polygons           new_polys;
        const LayerRegion *region;
        double             bridge_angle;
    };

    std::map<size_t, std::vector<CandidateSurface>> surfaces_by_layer;
    // Orca:
    // Detect use of lightning infill. Moved earlier in the function to pass to the gather and filter surfaces threads.
    bool has_lightning_infill = false;
    for (size_t i = 0; i < this->num_printing_regions(); i++) {
        if (this->printing_region(i).config().sparse_infill_pattern == ipLightning) {
            has_lightning_infill = true;
            break;
        }
    }

    // SECTION to gather and filter surfaces for expanding, and then cluster them by layer
    {
        // One bucket per layer rather than one shared concurrent_vector: each task writes only to
        // the layers it owns, so the candidates of a layer come out in the same order however the
        // work is split between threads. Draining a concurrent_vector instead handed the layers
        // their candidates in thread-arrival order, and the expansion below is order-dependent -
        // that is how the internal bridges of one project changed with the number of cores.
        std::vector<std::vector<CandidateSurface>> candidate_surfaces(this->layer_count());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, this->layers().size()), [po = static_cast<const PrintObject *>(this), &candidate_surfaces, has_lightning_infill](tbb::blocked_range<size_t> r) {
            PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
            for (size_t lidx = r.begin(); lidx < r.end(); lidx++) {
                const Layer *layer = po->get_layer(lidx);
                if (layer->lower_layer == nullptr) {
                    continue;
                }
                double spacing = layer->regions().front()->flow(frSolidInfill).scaled_spacing();
                // unsupported area will serve as a filter for polygons worth bridging.
                Polygons   unsupported_area;
                Polygons   lower_layer_solids;
                // Whether every fill surface of the lower layer prints at full density, which the early-out below needs. Kept
                // apart from the unchanged rule for what counts as a solid to expand.
                bool       dense_below = true;
                for (const LayerRegion *region : layer->lower_layer->regions()) {
                    Polygons fill_polys = to_polygons(region->fill_expolygons);
                    // initially consider the whole layer unsupported, but also gather solid layers to later cut off supported parts
                    unsupported_area.insert(unsupported_area.end(), fill_polys.begin(), fill_polys.end());
                    for (const Surface &surface : region->fill_surfaces) {
                        if (surface.surface_type != stInternal || region->region().config().sparse_infill_density.value == 100) {
                            Polygons p = to_polygons(surface.expolygon);
                            lower_layer_solids.insert(lower_layer_solids.end(), p.begin(), p.end());
                        }
                        dense_below = dense_below && prints_dense(surface, region->region().config(), po->config(), layer->lower_layer->id());
                    }
                }
                unsupported_area = closing(unsupported_area, float(SCALED_EPSILON));
                
                // Orca:
                // Don't filter small internal unsupported areas if the user has requested so.
                double expansion_multiplier = 3;
                if(po->config().dont_filter_internal_bridges.value !=ibfDisabled){
                    expansion_multiplier = 1;
                }
                // By expanding the lower layer solids, we avoid making bridges from the tiny internal overhangs that are (very likely) supported by previous layer solids
                // NOTE that we cannot filter out polygons worth bridging by their area, because sometimes there is a very small internal island that will grow into large hole
                lower_layer_solids = shrink(lower_layer_solids, 1 * spacing); // first remove thin regions that will not support anything
                // By shrinking the unsupported area, we avoid making bridges from narrow ensuring region along perimeters.
                unsupported_area   = shrink(unsupported_area, expansion_multiplier * spacing);
                // Then expand the solids back (opening), and further for parts supported by internal solids. Over a lower layer
                // printed at full density the expansion nearly always covers everything, which diff_expanded() proves at a
                // fraction of the cost. Where Clipper's own offset decimation folds a sliver of solid thinner than about 0.01
                // of the reach, about 16 µm here, its result may differ from the full expansion's; that is accepted.
                const float reach  = float((1 + expansion_multiplier) * spacing);
                unsupported_area   = dense_below ? diff_expanded(unsupported_area, lower_layer_solids, reach) :
                                                   diff(unsupported_area, expand(lower_layer_solids, reach));
                
                for (const LayerRegion *region : layer->regions()) {
                    SurfacesPtr region_internal_solids = region->fill_surfaces.filter_by_type(stInternalSolid);
                    for (const Surface *s : region_internal_solids) {
                        Polygons unsupported         = intersection(to_polygons(s->expolygon), unsupported_area);
                        
                        // Orca: If the user has selected to always support internal overhanging regions, no matter how small
                        // skip the filtering
                        if (po->config().dont_filter_internal_bridges.value == ibfNofilter){
                            // expand the unsupported area by 4x spacing to trigger internal bridging
                            unsupported = expand(unsupported, 4 * spacing);
                            candidate_surfaces[lidx].push_back(CandidateSurface(s, lidx, unsupported, region, 0));
                        }else{
                            // The following flag marks those surfaces, which overlap with unuspported area, but at least part of them is supported.
                            // These regions can be filtered by area, because they for sure are touching solids on lower layers, and it does not make sense to bridge their tiny overhangs
                            bool     partially_supported = area(unsupported) < area(to_polygons(s->expolygon)) - EPSILON;
                            if (!unsupported.empty() && (!partially_supported || area(unsupported) > 3 * 3 * spacing * spacing)) {
                                Polygons worth_bridging = intersection(to_polygons(s->expolygon), expand(unsupported, 4 * spacing));
                                // after we extracted the part worth briding, we go over the leftovers and merge the tiny ones back, to not brake the surface too much
                                for (const Polygon& p : diff(to_polygons(s->expolygon), expand(worth_bridging, spacing))) {
                                    double area = p.area();
                                    if (area < spacing * scale_(12.0) && area > spacing * spacing) {
                                        worth_bridging.push_back(p);
                                    }
                                }
                                worth_bridging = intersection(closing(worth_bridging, float(SCALED_EPSILON)), s->expolygon);
                                candidate_surfaces[lidx].push_back(CandidateSurface(s, lidx, worth_bridging, region, 0));
                                
#ifdef DEBUG_BRIDGE_OVER_INFILL
                                debug_draw(std::to_string(lidx) + "_candidate_surface_" + std::to_string(area(s->expolygon)),
                                           to_lines(region->layer()->lslices), to_lines(s->expolygon), to_lines(worth_bridging),
                                           to_lines(unsupported_area));
#endif
#ifdef DEBUG_BRIDGE_OVER_INFILL
                                debug_draw(std::to_string(lidx) + "_candidate_processing_" + std::to_string(area(unsupported)),
                                           to_lines(unsupported), to_lines(intersection(to_polygons(s->expolygon), expand(unsupported, 5 * spacing))),
                                           to_lines(diff(to_polygons(s->expolygon), expand(worth_bridging, spacing))),
                                           to_lines(unsupported_area));
#endif
                            }
                        }
                    }
                }
            }
        });

        for (size_t lidx = 0; lidx < candidate_surfaces.size(); ++lidx)
            if (!candidate_surfaces[lidx].empty())
                surfaces_by_layer[lidx] = std::move(candidate_surfaces[lidx]);
    }

    // LIGHTNING INFILL SECTION - If lightning infill is used somewhere, we check the areas that are going to be bridges, and those that rely on the 
    // lightning infill under them get expanded. This somewhat helps to ensure that most of the extrusions are anchored to the lightning infill at the ends.
    // It requires modifying this instance of print object in a specific way, so that we do not invalidate the pointers in our surfaces_by_layer structure.
    if (has_lightning_infill) {
        // Prepare backup data for the Layer Region infills. Before modfiyng the layer region, we backup its fill surfaces by moving! them into this map.
        // then a copy is created, modifiyed and passed to lightning infill generator. After generator is created, we restore the original state of the fills
        // again by moving the data from this map back to the layer regions. This ensures that pointers to surfaces stay valid.
        std::map<size_t, std::map<const LayerRegion *, SurfaceCollection>> backup_surfaces;
        for (size_t lidx = 0; lidx < this->layer_count(); lidx++) {
            backup_surfaces[lidx] = {};
        }

        // A layer is expanded only if a lightning region of the layer below has sparse infill, and expanding a layer
        // rewrites its own fill_surfaces - so doing both in one parallel_for raced: layer lidx read layer lidx-1's
        // fill_surfaces while another thread moved them out and rebuilt them. Split into a read-only parallel pass, a
        // serial decision pass and a write pass. A layer's expansion depends only on its own unmodified surfaces, so
        // it is computed up front for every candidate layer; which layers really get expanded is then decided bottom
        // up, each one looking at the layer below as expanded or not - exactly what a serial run decides.
        const size_t num_layers = this->layers().size();
        // Expanded fill surfaces of every layer that has bridge candidates, one SurfaceCollection per layer region.
        std::vector<std::vector<SurfaceCollection>> expanded_fills(num_layers);
        // Whether a lightning region of layer lidx has any sparse infill, as sliced and once expanded.
        std::vector<char> lightning_sparse(num_layers, 0);
        std::vector<char> lightning_sparse_expanded(num_layers, 0);
        auto has_lightning_sparse = [](const Layer *layer, const auto &fill_of) {
            for (size_t region_idx = 0; region_idx < layer->regions().size(); ++region_idx)
                if (layer->regions()[region_idx]->region().config().sparse_infill_pattern == ipLightning &&
                    !to_polygons(fill_of(region_idx).filter_by_type(stInternal)).empty())
                    return true;
            return false;
        };

        tbb::parallel_for(tbb::blocked_range<size_t>(0, num_layers), [po = static_cast<const PrintObject *>(this), &expanded_fills,
                                                                      &lightning_sparse, &lightning_sparse_expanded, &has_lightning_sparse,
                                                                      &surfaces_by_layer](tbb::blocked_range<size_t> r) {
            PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
            for (size_t lidx = r.begin(); lidx < r.end(); lidx++) {
                const Layer *layer = po->get_layer(lidx);
                lightning_sparse[lidx] = has_lightning_sparse(layer, [layer](size_t region_idx) -> const SurfaceCollection & {
                    return layer->regions()[region_idx]->fill_surfaces;
                });

                auto candidates = surfaces_by_layer.find(lidx);
                if (candidates == surfaces_by_layer.end() || layer->lower_layer == nullptr)
                    continue;

                // Copy the surfaces, the copy is modified and later discarded
                std::vector<SurfaceCollection> &fills = expanded_fills[lidx];
                fills.reserve(layer->regions().size());
                for (const LayerRegion *region : layer->regions())
                    fills.push_back(region->fill_surfaces);

                for (size_t region_idx = 0; region_idx < layer->regions().size(); ++region_idx) {
                    const LayerRegion *region = layer->regions()[region_idx];
                    SurfaceCollection &fill   = fills[region_idx];
                    ExPolygons sparse_infill = to_expolygons(fill.filter_by_type(stInternal));
                    ExPolygons solid_infill  = to_expolygons(fill.filter_by_type(stInternalSolid));

                    if (sparse_infill.empty()) {
                        break;
                    }
                    for (const auto &surface : candidates->second) {
                        if (surface.region != region)
                            continue;
                        ExPolygons expansion = intersection_ex(sparse_infill, expand(surface.new_polys, scaled<float>(3.0)));
                        solid_infill.insert(solid_infill.end(), expansion.begin(), expansion.end());
                    }

                    solid_infill  = union_safety_offset_ex(solid_infill);
                    sparse_infill = diff_ex(sparse_infill, solid_infill);

                    fill.remove_types({stInternalSolid, stInternal});
                    for (const ExPolygon &ep : solid_infill) {
                        fill.surfaces.emplace_back(stInternalSolid, ep);
                    }
                    for (const ExPolygon &ep : sparse_infill) {
                        fill.surfaces.emplace_back(stInternal, ep);
                    }
                }

                lightning_sparse_expanded[lidx] = has_lightning_sparse(layer, [&fills](size_t region_idx) -> const SurfaceCollection & {
                    return fills[region_idx];
                });
            }
        });

        std::vector<char> expand_layer(num_layers, 0);
        for (size_t lidx = 1; lidx < num_layers; lidx++) {
            if (expanded_fills[lidx].empty())
                continue;
            assert(this->get_layer(lidx)->lower_layer == this->get_layer(lidx - 1));
            expand_layer[lidx] = expand_layer[lidx - 1] ? lightning_sparse_expanded[lidx - 1] : lightning_sparse[lidx - 1];
        }

        for (size_t lidx = 0; lidx < num_layers; lidx++) {
            if (!expand_layer[lidx])
                continue;
            Layer *layer = this->get_layer(lidx);
            for (size_t region_idx = 0; region_idx < layer->regions().size(); ++region_idx) {
                LayerRegion *region = layer->regions()[region_idx];
                backup_surfaces[lidx][region] = std::move(
                    region->fill_surfaces); // Make backup copy by move!! so that pointers in candidate surfaces stay valid
                region->fill_surfaces = std::move(expanded_fills[lidx][region_idx]);
            }
        }
        expanded_fills.clear();

        // Use the modified surfaces to generate expanded lightning anchors
        this->m_lightning_generator = this->prepare_lightning_infill_data();

        // And now restore carefully the original surfaces, again using move to avoid reallocation and preserving the validity of the
        // pointers in surface candidates
        for (size_t lidx = 0; lidx < this->layer_count(); lidx++) {
            Layer *layer = this->get_layer(lidx);
            for (LayerRegion *region : layer->regions()) {
                if (backup_surfaces[lidx].find(region) != backup_surfaces[lidx].end()) {
                    region->fill_surfaces = std::move(backup_surfaces[lidx][region]);
                }
            }
        }
    }

    std::map<size_t, Polylines> infill_lines;
    // SECTION to generate infill polylines
    {
        std::vector<std::pair<const Surface *, const Layer *>> surfaces_w_layer;
        for (const auto &pair : surfaces_by_layer) {
            for (const CandidateSurface &c : pair.second) {
                surfaces_w_layer.emplace_back(c.original_surface, c.region->m_layer);
            }
        }

        this->m_adaptive_fill_octrees = this->prepare_adaptive_infill_data(surfaces_w_layer);
        this->m_adaptive_infill_fields    = this->prepare_adaptive_infill_fields();

        std::vector<size_t> layers_to_generate_infill;
        for (const auto &pair : surfaces_by_layer) {
            assert(pair.first > 0);
            infill_lines[pair.first - 1] = {};
            layers_to_generate_infill.push_back(pair.first - 1);
        }

        tbb::parallel_for(tbb::blocked_range<size_t>(0, layers_to_generate_infill.size()), [po = static_cast<const PrintObject *>(this),
                                                                                            &layers_to_generate_infill,
                                                                                            &infill_lines](tbb::blocked_range<size_t> r) {
            PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
            for (size_t job_idx = r.begin(); job_idx < r.end(); job_idx++) {
                size_t lidx = layers_to_generate_infill[job_idx];
                infill_lines.at(
                    lidx) = po->get_layer(lidx)->generate_sparse_infill_polylines_for_anchoring(&po->m_adaptive_fill_octrees,
                                                                                                po->m_lightning_generator.get());
            }
        });
#ifdef DEBUG_BRIDGE_OVER_INFILL
        for (const auto &il : infill_lines) {
            debug_draw(std::to_string(il.first) + "_infill_lines", to_lines(get_layer(il.first)->lslices), to_lines(il.second), {}, {});
        }
#endif
    }

    // cluster layers by depth needed for thick bridges. Each cluster is to be processed by single thread sequentially, so that bridges cannot appear one on another
    std::vector<std::vector<size_t>> clustered_layers_for_threads;
    float target_flow_height_factor = 0.9f;
    {
        std::vector<size_t> layers_with_candidates;
        std::map<size_t, Polygons> layer_area_covered_by_candidates;
        for (const auto& pair : surfaces_by_layer) {
            layers_with_candidates.push_back(pair.first);
            layer_area_covered_by_candidates[pair.first] = {};
        }

        // prepare inflated filter for each candidate on each layer. layers will be put into single thread cluster if they are close to each other (z-axis-wise)
        // and if the inflated AABB polygons overlap somewhere
        tbb::parallel_for(tbb::blocked_range<size_t>(0, layers_with_candidates.size()), [&layers_with_candidates, &surfaces_by_layer,
                                                                                         &layer_area_covered_by_candidates](
                                                                                            tbb::blocked_range<size_t> r) {
            PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
            for (size_t job_idx = r.begin(); job_idx < r.end(); job_idx++) {
                size_t lidx = layers_with_candidates[job_idx];
                for (const auto &candidate : surfaces_by_layer.at(lidx)) {
                    Polygon candiate_inflated_aabb = get_extents(candidate.new_polys).inflated(scale_(7)).polygon();
                    layer_area_covered_by_candidates.at(lidx) = union_(layer_area_covered_by_candidates.at(lidx),
                                                                       Polygons{candiate_inflated_aabb});
                }
            }
        });

        // note: surfaces_by_layer is ordered map
        for (auto pair : surfaces_by_layer) {
            if (clustered_layers_for_threads.empty() ||
                this->get_layer(clustered_layers_for_threads.back().back())->print_z <
                    this->get_layer(pair.first)->print_z -
                        this->get_layer(pair.first)->regions()[0]->bridging_flow(frSolidInfill, true).height() * target_flow_height_factor -
                        EPSILON ||
                intersection(layer_area_covered_by_candidates[clustered_layers_for_threads.back().back()],
                             layer_area_covered_by_candidates[pair.first])
                    .empty()) {
                clustered_layers_for_threads.push_back({pair.first});
            } else {
                clustered_layers_for_threads.back().push_back(pair.first);
            }
        }

#ifdef DEBUG_BRIDGE_OVER_INFILL
        std::cout << "BRIDGE OVER INFILL CLUSTERED LAYERS FOR SINGLE THREAD" << std::endl;
        for (auto cluster : clustered_layers_for_threads) {
            std::cout << "CLUSTER: ";
            for (auto l : cluster) {
                std::cout << l << "  ";
            }
            std::cout << std::endl;
        }
#endif
    }

    // LAMBDA to gather areas with sparse infill deep enough that we can fit thick bridges there.
    // target_flow_height is the depth a thick bridge sinks to, target_flow_height_factor of its height already: the
    // caller applies the factor. Applying it again here looked only 0.81 of a thread deep.
    auto gather_areas_w_depth = [](const PrintObject *po, int lidx, float target_flow_height) {
        // Gather layers sparse infill areas, to depth defined by used bridge flow
        ExPolygons layers_sparse_infill{};
        ExPolygons not_sparse_infill{};
        double   bottom_z = po->get_layer(lidx)->print_z - target_flow_height - EPSILON;
        for (int i = int(lidx) - 1; i >= 0; --i) {
            // Stop iterating if layer is lower than bottom_z and at least one iteration was made
            const Layer *layer = po->get_layer(i);
            if (layer->print_z < bottom_z && i < int(lidx) - 1)
                break;

            for (const LayerRegion *region : layer->regions()) {
                bool has_low_density = region->region().config().sparse_infill_density.value < 100;
                for (const Surface &surface : region->fill_surfaces) {
                    if ((surface.surface_type == stInternal && has_low_density) || surface.surface_type == stInternalVoid ) {
                        layers_sparse_infill.push_back(surface.expolygon);
                    } else {
                        not_sparse_infill.push_back(surface.expolygon);
                    }
                }
            }
        }
        layers_sparse_infill = union_ex(layers_sparse_infill);
        layers_sparse_infill = closing_ex(layers_sparse_infill, float(SCALED_EPSILON));
        not_sparse_infill    = union_ex(not_sparse_infill);
        not_sparse_infill    = closing_ex(not_sparse_infill, float(SCALED_EPSILON));
        return diff(layers_sparse_infill, not_sparse_infill);
    };

    // Ultra: how far the lines of a bridge over `area` reach at most when they run at `angle`: the extent that way of the
    // piece that is longest that way.
    auto longest_reach = [](Polygons area, double angle) {
        polygons_rotate(area, -angle);
        coord_t reach = 0;
        for (const Polygon &piece : area)
            reach = std::max(reach, get_extents(piece).size().x());
        return double(reach);
    };

    // Orca: Extend scan sections to the nearest anchors and reconstruct the bridge area.
    // scan_spacing controls boundary sampling independently of the extrusion spacing;
    // anchoring overlap and smoothing thresholds still use the physical bridging flow.
    auto construct_anchored_polygon = [](Polygons bridged_area, Lines anchors, const Flow &bridging_flow, double bridging_angle, coord_t scan_spacing) {
        auto lines_rotate = [](Lines &lines, double cos_angle, double sin_angle) {
            for (Line &l : lines) {
                double ax = double(l.a.x());
                double ay = double(l.a.y());
                l.a.x()   = coord_t(round(cos_angle * ax - sin_angle * ay));
                l.a.y()   = coord_t(round(cos_angle * ay + sin_angle * ax));
                double bx = double(l.b.x());
                double by = double(l.b.y());
                l.b.x()   = coord_t(round(cos_angle * bx - sin_angle * by));
                l.b.y()   = coord_t(round(cos_angle * by + sin_angle * bx));
            }
        };

        auto segments_overlap = [](coord_t alow, coord_t ahigh, coord_t blow, coord_t bhigh) {
            return (alow >= blow && alow <= bhigh) || (ahigh >= blow && ahigh <= bhigh) || (blow >= alow && blow <= ahigh) ||
                   (bhigh >= alow && bhigh <= ahigh);
        };

        Polygons expanded_bridged_area{};
        double   aligning_angle = -bridging_angle + PI * 0.5;
        {
            polygons_rotate(bridged_area, aligning_angle);
            lines_rotate(anchors, cos(aligning_angle), sin(aligning_angle));
            BoundingBox bb_x = get_extents(bridged_area);
            BoundingBox bb_y = get_extents(anchors);

            const size_t n_vlines = (bb_x.max.x() - bb_x.min.x() + scan_spacing - 1) / scan_spacing;
            std::vector<Line> vertical_lines(n_vlines);
            for (size_t i = 0; i < n_vlines; i++) {
                // Orca: Sample the center of each reconstructed strip. Its edges lie
                // half a scan step away, even when the sampling is finer than extrusion.
                coord_t x           = bb_x.min.x() + (i + 0.5) * scan_spacing;
                coord_t y_min       = bb_y.min.y() - bridging_flow.scaled_spacing();
                coord_t y_max       = bb_y.max.y() + bridging_flow.scaled_spacing();
                vertical_lines[i].a = Point{x, y_min};
                vertical_lines[i].b = Point{x, y_max};
            }

            auto anchors_and_walls_tree = AABBTreeLines::LinesDistancer<Line>{std::move(anchors)};
            auto bridged_area_tree      = AABBTreeLines::LinesDistancer<Line>{to_lines(bridged_area)};

            std::vector<std::vector<Line>> polygon_sections(n_vlines);
            for (size_t i = 0; i < n_vlines; i++) {
                auto area_intersections = bridged_area_tree.intersections_with_line<true>(vertical_lines[i]);
                for (int intersection_idx = 0; intersection_idx < int(area_intersections.size()) - 1; intersection_idx++) {
                    if (bridged_area_tree.outside(
                            (area_intersections[intersection_idx].first + area_intersections[intersection_idx + 1].first) / 2) < 0) {
                        polygon_sections[i].emplace_back(area_intersections[intersection_idx].first,
                                                         area_intersections[intersection_idx + 1].first);
                    }
                }
                auto anchors_intersections = anchors_and_walls_tree.intersections_with_line<true>(vertical_lines[i]);

                for (Line &section : polygon_sections[i]) {
                    auto maybe_below_anchor = std::upper_bound(anchors_intersections.rbegin(), anchors_intersections.rend(), section.a,
                                                               [](const Point &a, const std::pair<Point, size_t> &b) {
                                                                   return a.y() > b.first.y();
                                                               });
                    if (maybe_below_anchor != anchors_intersections.rend()) {
                        section.a = maybe_below_anchor->first;
                        section.a.y() -= bridging_flow.scaled_width() * (0.5 + 0.5);
                    }

                    auto maybe_upper_anchor = std::upper_bound(anchors_intersections.begin(), anchors_intersections.end(), section.b,
                                                               [](const Point &a, const std::pair<Point, size_t> &b) {
                                                                   return a.y() < b.first.y();
                                                               });
                    if (maybe_upper_anchor != anchors_intersections.end()) {
                        section.b = maybe_upper_anchor->first;
                        section.b.y() += bridging_flow.scaled_width() * (0.5 + 0.5);
                    }
                }

                for (int section_idx = 0; section_idx < int(polygon_sections[i].size()) - 1; section_idx++) {
                    Line &section_a = polygon_sections[i][section_idx];
                    Line &section_b = polygon_sections[i][section_idx + 1];
                    if (segments_overlap(section_a.a.y(), section_a.b.y(), section_b.a.y(), section_b.b.y())) {
                        section_b.a = section_a.a.y() < section_b.a.y() ? section_a.a : section_b.a;
                        section_b.b = section_a.b.y() < section_b.b.y() ? section_b.b : section_a.b;
                        section_a.a = section_a.b;
                    }
                }

                polygon_sections[i].erase(std::remove_if(polygon_sections[i].begin(), polygon_sections[i].end(),
                                                         [](const Line &s) { return s.a == s.b; }),
                                          polygon_sections[i].end());
                std::sort(polygon_sections[i].begin(), polygon_sections[i].end(),
                          [](const Line &a, const Line &b) {
                              // The sections of one vertical line are disjoint by construction, so
                              // ordering them by their own endpoints gives the intended order - and
                              // unlike the old `a.a.y() < b.b.y()` it is a strict weak ordering, so
                              // std::sort is not left with undefined behaviour when two coincide.
                              return a.a.y() != b.a.y() ? a.a.y() < b.a.y() : a.b.y() < b.b.y();
                          });
            }

            // Orca: Reconstruct the polygon from scan sections. At discontinuities and
            // strip starts/ends, use half the scan step for the X offsets; using half an
            // extrusion spacing would overlap the finer strips and distort curved anchors.
            struct TracedPoly
            {
                Points lows;
                Points highs;
            };

            std::vector<TracedPoly> current_traced_polys;
            for (const auto &polygon_slice : polygon_sections) {
                std::unordered_set<const Line *> used_segments;
                for (TracedPoly &traced_poly : current_traced_polys) {
                    auto candidates_begin = std::upper_bound(polygon_slice.begin(), polygon_slice.end(), traced_poly.lows.back(),
                                                             [](const Point &low, const Line &seg) { return seg.b.y() > low.y(); });
                    auto candidates_end   = std::upper_bound(polygon_slice.begin(), polygon_slice.end(), traced_poly.highs.back(),
                                                             [](const Point &high, const Line &seg) { return seg.a.y() > high.y(); });

                    bool segment_added = false;
                    for (auto candidate = candidates_begin; candidate != candidates_end && !segment_added; candidate++) {
                        if (used_segments.find(&(*candidate)) != used_segments.end()) {
                            continue;
                        }

                        if ((traced_poly.lows.back() - candidate->a).cast<double>().squaredNorm() <
                            36.0 * double(bridging_flow.scaled_spacing()) * bridging_flow.scaled_spacing()) {
                            traced_poly.lows.push_back(candidate->a);
                        } else {
                            traced_poly.lows.push_back(traced_poly.lows.back() + Point{scan_spacing / 2, 0});
                            traced_poly.lows.push_back(candidate->a - Point{scan_spacing / 2, 0});
                            traced_poly.lows.push_back(candidate->a);
                        }

                        if ((traced_poly.highs.back() - candidate->b).cast<double>().squaredNorm() <
                            36.0 * double(bridging_flow.scaled_spacing()) * bridging_flow.scaled_spacing()) {
                            traced_poly.highs.push_back(candidate->b);
                        } else {
                            traced_poly.highs.push_back(traced_poly.highs.back() + Point{scan_spacing / 2, 0});
                            traced_poly.highs.push_back(candidate->b - Point{scan_spacing / 2, 0});
                            traced_poly.highs.push_back(candidate->b);
                        }
                        segment_added = true;
                        used_segments.insert(&(*candidate));
                    }

                    if (!segment_added) {
                        // Orca: No section continues this strip; close at its right edge.
                        traced_poly.lows.push_back(traced_poly.lows.back() + Point{scan_spacing / 2, 0});
                        traced_poly.highs.push_back(traced_poly.highs.back() + Point{scan_spacing / 2, 0});
                        Polygon &new_poly = expanded_bridged_area.emplace_back(std::move(traced_poly.lows));
                        new_poly.points.insert(new_poly.points.end(), traced_poly.highs.rbegin(), traced_poly.highs.rend());
                        traced_poly.lows.clear();
                        traced_poly.highs.clear();
                    }
                }

                current_traced_polys.erase(std::remove_if(current_traced_polys.begin(), current_traced_polys.end(),
                                                          [](const TracedPoly &tp) { return tp.lows.empty(); }),
                                           current_traced_polys.end());

                for (const auto &segment : polygon_slice) {
                    if (used_segments.find(&segment) == used_segments.end()) {
                        TracedPoly &new_tp = current_traced_polys.emplace_back();
                        new_tp.lows.push_back(segment.a - Point{scan_spacing / 2, 0});
                        new_tp.lows.push_back(segment.a);
                        new_tp.highs.push_back(segment.b - Point{scan_spacing / 2, 0});
                        new_tp.highs.push_back(segment.b);
                    }
                }
            }

            // add not closed polys
            for (TracedPoly &traced_poly : current_traced_polys) {
                Polygon &new_poly = expanded_bridged_area.emplace_back(std::move(traced_poly.lows));
                new_poly.points.insert(new_poly.points.end(), traced_poly.highs.rbegin(), traced_poly.highs.rend());
            }
            expanded_bridged_area = union_safety_offset(expanded_bridged_area);
        }

        polygons_rotate(expanded_bridged_area, -aligning_angle);
        return expanded_bridged_area;
    };

    tbb::parallel_for(tbb::blocked_range<size_t>(0, clustered_layers_for_threads.size()), [po = static_cast<const PrintObject *>(this),
                                                                                           target_flow_height_factor, &surfaces_by_layer,
                                                                                           &clustered_layers_for_threads,
                                                                                           gather_areas_w_depth, &infill_lines,
                                                                                           construct_anchored_polygon, longest_reach](
                                                                                              tbb::blocked_range<size_t> r) {
        PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
        for (size_t cluster_idx = r.begin(); cluster_idx < r.end(); cluster_idx++) {
            for (size_t job_idx = 0; job_idx < clustered_layers_for_threads[cluster_idx].size(); job_idx++) {
                size_t       lidx  = clustered_layers_for_threads[cluster_idx][job_idx];
                const Layer *layer = po->get_layer(lidx);
                // this thread has exclusive access to all surfaces in layers enumerated in
                // clustered_layers_for_threads[cluster_idx]

                // Presort the candidate polygons. This will help choose the same angle for neighbournig surfaces, that
                // would otherwise compete over anchoring sparse infill lines, leaving one area unachored
                std::sort(surfaces_by_layer[lidx].begin(), surfaces_by_layer[lidx].end(),
                          [](const CandidateSurface &left, const CandidateSurface &right) {
                              auto a = get_extents(left.new_polys);
                              auto b = get_extents(right.new_polys);

                              if (a.min.x() == b.min.x()) {
                                  return a.min.y() < b.min.y();
                              };
                              return a.min.x() < b.min.x();
                          });
                if (surfaces_by_layer[lidx].size() > 2) {
                    Vec2d origin = get_extents(surfaces_by_layer[lidx].front().new_polys).max.cast<double>();
                    std::stable_sort(surfaces_by_layer[lidx].begin() + 1, surfaces_by_layer[lidx].end(),
                                     [origin](const CandidateSurface &left, const CandidateSurface &right) {
                                         auto a = get_extents(left.new_polys);
                                         auto b = get_extents(right.new_polys);

                                         return (origin - a.min.cast<double>()).squaredNorm() <
                                                (origin - b.min.cast<double>()).squaredNorm();
                                     });
                }

                // Gather deep infill areas, where thick bridges fit
                coordf_t spacing            = surfaces_by_layer[lidx].front().region->bridging_flow(frSolidInfill, true).scaled_spacing();
                coordf_t target_flow_height = surfaces_by_layer[lidx].front().region->bridging_flow(frSolidInfill, true).height() *
                                              target_flow_height_factor;
                Polygons deep_infill_area = gather_areas_w_depth(po, lidx, target_flow_height);

                {
                    // Now also remove area that has been already filled on lower layers by bridging expansion - For this
                    // reason we did the clustering of layers per thread.
                    Polygons filled_polyons_on_lower_layers;
                    double   bottom_z = layer->print_z - target_flow_height - EPSILON;
                    if (job_idx > 0) {
                        for (int lower_job_idx = job_idx - 1; lower_job_idx >= 0; lower_job_idx--) {
                            size_t       lower_layer_idx = clustered_layers_for_threads[cluster_idx][lower_job_idx];
                            const Layer *lower_layer     = po->get_layer(lower_layer_idx);
                            if (lower_layer->print_z >= bottom_z) {
                                for (const auto &c : surfaces_by_layer[lower_layer_idx]) {
                                    filled_polyons_on_lower_layers.insert(filled_polyons_on_lower_layers.end(), c.new_polys.begin(),
                                                                          c.new_polys.end());
                                }
                            } else {
                                break;
                            }
                        }
                    }
                    deep_infill_area = diff(deep_infill_area, filled_polyons_on_lower_layers);
                }

                deep_infill_area = expand(deep_infill_area, spacing * 1.5);

                // Now gather expansion polygons - internal infill on current layer, from which we can cut off anchors
                Polygons lightning_area;
                Polygons expansion_area;
                Polygons total_fill_area;
                Polygons total_top_area;
                for (const LayerRegion *region : layer->regions()) {
                    Polygons top_polys = to_polygons(region->fill_surfaces.filter_by_types({stTop}));
                    total_top_area.insert(total_top_area.end(), top_polys.begin(), top_polys.end());
                    Polygons internal_polys = to_polygons(region->fill_surfaces.filter_by_types({stInternal, stInternalSolid}));
                    expansion_area.insert(expansion_area.end(), internal_polys.begin(), internal_polys.end());
                    Polygons fill_polys = to_polygons(region->fill_expolygons);
                    total_fill_area.insert(total_fill_area.end(), fill_polys.begin(), fill_polys.end());
                    if (region->region().config().sparse_infill_pattern == ipLightning) {
                        Polygons l = to_polygons(region->fill_surfaces.filter_by_type(stInternal));
                        lightning_area.insert(lightning_area.end(), l.begin(), l.end());
                    }
                }
                total_fill_area   = closing(total_fill_area, float(SCALED_EPSILON));
                expansion_area    = closing(expansion_area, float(SCALED_EPSILON));
                expansion_area    = intersection(expansion_area, deep_infill_area);
                // A bridge reaching into a region of another filament would print that region's area in its own filament.
                std::map<unsigned int, Polygons> fill_area_by_filament;
                for (const LayerRegion *region : layer->regions())
                    append(fill_area_by_filament[region->region().extruder(frSolidInfill)], to_polygons(region->fill_expolygons));
                if (fill_area_by_filament.size() > 1) {
                    for (auto &filament_area : fill_area_by_filament)
                        filament_area.second = closing(filament_area.second, float(SCALED_EPSILON));
                } else
                    fill_area_by_filament.clear();
                // Orca: Preserve the real lower-layer anchors for every candidate in this
                // layer. Replacing this shared set for one pattern also changes later regions,
                // and synthetic straight lines can claim support where no infill is printed.
                const Polylines anchors = intersection_pl(infill_lines[lidx - 1], shrink(expansion_area, spacing));
                // Orca: Without filtering, keep narrow areas too, down to the width limit that selected the candidates.
                const double min_half_width = po->config().dont_filter_internal_bridges.value == ibfNofilter ? 1. : 3.;
                Polygons internal_unsupported_area = shrink(deep_infill_area, spacing * (1.5 + min_half_width));

#ifdef DEBUG_BRIDGE_OVER_INFILL
                debug_draw(std::to_string(lidx) + "_" + std::to_string(cluster_idx) + "_" + std::to_string(job_idx) + "_" + "_total_area",
                           to_lines(total_fill_area), to_lines(expansion_area), to_lines(deep_infill_area), to_lines(anchors));
#endif

                std::vector<CandidateSurface> expanded_surfaces;
                expanded_surfaces.reserve(surfaces_by_layer[lidx].size());
                for (const CandidateSurface &candidate : surfaces_by_layer[lidx]) {
                    const auto &region_config = candidate.region->region().config();
                    const bool turning_pattern = region_config.sparse_infill_pattern == ipHilbertCurve ||
                                                 region_config.sparse_infill_pattern == ipOctagramSpiral;
                    const Flow &flow              = candidate.region->bridging_flow(frSolidInfill, true);
                    ExPolygons  bridge_components = intersection_ex(expand(candidate.new_polys, flow.scaled_spacing()), deep_infill_area);
                    // Orca: Filter whole bridge areas so their holes remain holes.
                    bridge_components.erase(std::remove_if(bridge_components.begin(), bridge_components.end(),
                                                           [&internal_unsupported_area](const ExPolygon &component) {
                                                               return intersection_ex(component, internal_unsupported_area).empty();
                                                           }),
                                            bridge_components.end());
                    Polygons area_to_be_bridge = to_polygons(std::move(bridge_components));

                    Polygons limiting_area = union_(area_to_be_bridge, expansion_area);

                    if (area_to_be_bridge.empty())
                        continue;

                    Polylines boundary_plines = to_polylines(expand(total_fill_area, 1.3f * flow.scaled_spacing()));
                    {
                        Polylines limiting_plines = to_polylines(expand(limiting_area, 0.3f * flow.scaled_spacing()));
                        boundary_plines.insert(boundary_plines.end(), limiting_plines.begin(), limiting_plines.end());
                    }

#ifdef DEBUG_BRIDGE_OVER_INFILL
                    int r = rand();
                    debug_draw(std::to_string(lidx) + "_" + std::to_string(cluster_idx) + "_" + std::to_string(job_idx) + "_" +
                                   "_anchors_" + std::to_string(r),
                               to_lines(area_to_be_bridge), to_lines(boundary_plines), to_lines(anchors), to_lines(expansion_area));
#endif

                    double bridging_angle = -1.;
                    if (!anchors.empty() && turning_pattern) {
                        // Orca: Keep adjacent bridges over Hilbert/Octagram aligned despite
                        // their many local turning directions. Use the lower layer's rotation,
                        // since that is the infill supporting the bridge, not the current layer's.
                        for (const LayerRegion *lower_region : layer->lower_layer->regions()) {
                            // Orca: Apply the configured direction only if the same region has
                            // sparse infill below this bridge. A height modifier may put another
                            // pattern underneath, requiring the geometry-based fallback below.
                            if (&lower_region->region() != &candidate.region->region() ||
                                intersection(area_to_be_bridge, to_polygons(lower_region->fill_surfaces.filter_by_type(stInternal))).empty())
                                continue;
                            bridging_angle = calculate_infill_rotation_angle(po, layer->lower_layer->id(), region_config.infill_direction.value,
                                                                            region_config.sparse_infill_rotate_template.value) + 0.5 * PI;
                            // Orca: Apply model alignment as infill generation does, then normalize
                            // the undirected bridge angle to [0, PI), including negative rotations.
                            if (region_config.align_infill_direction_to_model) {
                                const auto &m = po->trafo().matrix();
                                bridging_angle += std::atan2(double(m(1, 0)), double(m(0, 0)));
                            }
                            bridging_angle = std::fmod(bridging_angle, PI);
                            if (bridging_angle < 0.)
                                bridging_angle += PI;
                            break;
                        }
                    }
                    // Orca: A different region below (e.g. a height modifier) needs the actual anchor
                    // directions. When there are no sparse anchors, use the expansion boundaries.
                    // Ultra: keep the existing 3D Honeycomb / Cross Hatch fixed-angle fallback;
                    // Orca already removed that from the helper, but Ultra still relies on it.
                    if (bridging_angle < 0.) {
                        const InfillPattern pattern = region_config.sparse_infill_pattern.value;
                        if (!anchors.empty() && (pattern == ip3DHoneycomb || pattern == ipCrossHatch))
                            bridging_angle = (region_config.infill_direction.value + 45.0) * 2.0 * M_PI / 360.;
                        else
                            bridging_angle = determine_bridging_angle(area_to_be_bridge, to_lines(anchors.empty() ? boundary_plines : anchors));
                    }

                    // Orca: Preserve the user's absolute or relative internal bridge angle
                    // override after automatic direction selection.
                    if (candidate.region->region().config().internal_bridge_angle.value > 0) {
                        const double custom_angle_rad = Geometry::deg2rad(region_config.internal_bridge_angle.value);
                        if (region_config.relative_bridge_angle.value)
                            bridging_angle += custom_angle_rad;
                        else {
                            bridging_angle = custom_angle_rad;
                            if (region_config.align_infill_direction_to_model) {
                                const auto &m = po->trafo().matrix();
                                bridging_angle += std::atan2(double(m(1, 0)), double(m(0, 0)));
                            }
                        }
                    }

                    // Orca: Changing the bridge direction must not change its physical supports.
                    // Extend to actual sparse infill or the existing boundary anchors, never to
                    // a synthetic grid that merely has the same nominal angle and spacing.
                    boundary_plines.insert(boundary_plines.end(), anchors.begin(), anchors.end());
                    if (!lightning_area.empty() && !intersection(area_to_be_bridge, lightning_area).empty()) {
                        boundary_plines = intersection_pl(boundary_plines, expand(area_to_be_bridge, scale_(10)));
                    }
                    // Orca: Use four samples per extrusion spacing for Hilbert/Octagram so the
                    // reconstructed boundary follows rounded anchors instead of cutting corners.
                    // Keep the original step for other patterns and at least one coordinate unit
                    // after integer division. This changes boundary accuracy, not infill density.
                    const coord_t scan_spacing = std::max(coord_t(1), flow.scaled_spacing() / (turning_pattern ? 4 : 1));
                    Polygons bridging_area = construct_anchored_polygon(area_to_be_bridge, to_lines(boundary_plines), flow, bridging_angle, scan_spacing);

                    // Ultra: with no sparse lines beneath (0% infill), the vote above went by the walls nearest the bridge's
                    // outline. That says nothing of how far apart they are, and the vote skips the outline's last edge, so
                    // over a hollow rectangle the bridge ran the long way or the short by where its outline started. Turn it
                    // a quarter where that makes its lines clearly shorter, unless the user set the angle.
                    if (anchors.empty() && region_config.internal_bridge_angle.value <= 0) {
                        // Kept above zero: a surface's bridge_angle below zero means that it has none.
                        const double turned_angle = std::max(0.001, bridging_angle >= 0.5 * PI ? bridging_angle - 0.5 * PI : bridging_angle + 0.5 * PI);
                        Polygons     turned_area  = construct_anchored_polygon(area_to_be_bridge, to_lines(boundary_plines), flow, turned_angle, scan_spacing);
                        if (!turned_area.empty() && longest_reach(turned_area, turned_angle) < 0.9 * longest_reach(bridging_area, bridging_angle)) {
                            bridging_angle = turned_angle;
                            bridging_area  = std::move(turned_area);
                        }
                    }

                    // Check collision with other expanded surfaces
                    {
                        bool     reconstruct       = false;
                        Polygons tmp_expanded_area = expand(bridging_area, 3.0f * flow.scaled_spacing());
                        for (const CandidateSurface &s : expanded_surfaces) {
                            if (!intersection(s.new_polys, tmp_expanded_area).empty()) {
                                bridging_angle = s.bridge_angle;
                                reconstruct    = true;
                                break;
                            }
                        }
                        if (reconstruct) {
                            // Orca: Retain the same sampling accuracy when matching a nearby
                            // bridge's direction; rebuilding must not lose the curved supports.
                            bridging_area = construct_anchored_polygon(area_to_be_bridge, to_lines(boundary_plines), flow, bridging_angle, scan_spacing);
                        }
                    }

                    // Orca: Keep fine details for better anchoring
                    // bridging_area         = opening(bridging_area, flow.scaled_spacing());
                    bridging_area          = opening(bridging_area, flow.scaled_spacing() * 0.75f);
                    bridging_area          = closing(bridging_area, flow.scaled_spacing());
                    bridging_area          = intersection(bridging_area, limiting_area);
                    bridging_area          = intersection(bridging_area, total_fill_area);
                    if (!fill_area_by_filament.empty())
                        bridging_area      = intersection(bridging_area, fill_area_by_filament.at(candidate.region->region().extruder(frSolidInfill)));
                    bridging_area          = diff(bridging_area, total_top_area);
                    expansion_area         = diff(expansion_area, bridging_area);

#ifdef DEBUG_BRIDGE_OVER_INFILL
                    debug_draw(std::to_string(lidx) + "_" + std::to_string(cluster_idx) + "_" + std::to_string(job_idx) + "_" + "_expanded_bridging" +  std::to_string(r),
                               to_lines(layer->lslices), to_lines(boundary_plines), to_lines(candidate.new_polys), to_lines(bridging_area));
#endif

                    expanded_surfaces.push_back(CandidateSurface(candidate.original_surface, candidate.layer_index, bridging_area,
                                                                 candidate.region, bridging_angle));
                }
                surfaces_by_layer[lidx].swap(expanded_surfaces);
                expanded_surfaces.clear();
            }
        }
    });

    BOOST_LOG_TRIVIAL(info) << "Bridge over infill - Directions and expanded surfaces computed" << log_memory_info();

    tbb::parallel_for(tbb::blocked_range<size_t>(0, this->layers().size()), [po = this, &surfaces_by_layer](tbb::blocked_range<size_t> r) {
        PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
        for (size_t lidx = r.begin(); lidx < r.end(); lidx++) {
            if (surfaces_by_layer.find(lidx) == surfaces_by_layer.end() && surfaces_by_layer.find(lidx + 1) == surfaces_by_layer.end())
                continue;
            Layer *layer = po->get_layer(lidx);

            Polygons cut_from_infill{};
            if (surfaces_by_layer.find(lidx) != surfaces_by_layer.end()) {
                for (const auto &surface : surfaces_by_layer.at(lidx)) {
                    cut_from_infill.insert(cut_from_infill.end(), surface.new_polys.begin(), surface.new_polys.end());
                }
            }

            Polygons additional_ensuring_areas{};
            if (surfaces_by_layer.find(lidx + 1) != surfaces_by_layer.end()) {
                for (const auto &surface : surfaces_by_layer.at(lidx + 1)) {
                    auto additional_area = diff(surface.new_polys,
                                                shrink(surface.new_polys, surface.region->flow(frSolidInfill).scaled_spacing()));
                    additional_ensuring_areas.insert(additional_ensuring_areas.end(), additional_area.begin(), additional_area.end());
                }
            }

            for (LayerRegion *region : layer->regions()) {
                Surfaces new_surfaces;

                Polygons near_perimeters = to_polygons(union_safety_offset_ex(to_polygons(region->fill_surfaces.surfaces)));
                near_perimeters          = diff(near_perimeters, shrink(near_perimeters, region->flow(frSolidInfill).scaled_spacing()));
                ExPolygons additional_ensuring = intersection_ex(additional_ensuring_areas, near_perimeters);

                SurfacesPtr internal_infills = region->fill_surfaces.filter_by_type(stInternal);
                // Orca #16570: Sloping walls shift adjacent infill contours, so their boundary bands
                // may intersect in a strip too narrow to print. Widen these contacts into
                // sparse infill to retain support after the fill's half-spacing inset.
                additional_ensuring = intersection_ex(internal_infills,
                    expand_ex(to_polygons(additional_ensuring), region->flow(frSolidInfill).scaled_spacing()));
                ExPolygons new_internal_infills = diff_ex(internal_infills, cut_from_infill);
                new_internal_infills            = diff_ex(new_internal_infills, additional_ensuring);
                for (const ExPolygon &ep : new_internal_infills) {
                    new_surfaces.emplace_back(stInternal, ep);
                }

                SurfacesPtr internal_solids = region->fill_surfaces.filter_by_type(stInternalSolid);
                if (surfaces_by_layer.find(lidx) != surfaces_by_layer.end()) {
                    for (const CandidateSurface &cs : surfaces_by_layer.at(lidx)) {
                        for (const Surface *surface : internal_solids) {
                            if (cs.original_surface == surface) {
                                Surface tmp{*surface, {}};
                                tmp.surface_type = stInternalBridge;
                                tmp.bridge_angle = cs.bridge_angle;
                                for (const ExPolygon &ep : union_ex(cs.new_polys)) {
                                    new_surfaces.emplace_back(tmp, ep);
                                }
                                break;
                            }
                        }
                    }
                }
                ExPolygons new_internal_solids = to_expolygons(internal_solids);
                new_internal_solids.insert(new_internal_solids.end(), additional_ensuring.begin(), additional_ensuring.end());
                new_internal_solids = diff_ex(new_internal_solids, cut_from_infill);
                new_internal_solids = union_safety_offset_ex(new_internal_solids);
                for (const ExPolygon &ep : new_internal_solids) {
                    new_surfaces.emplace_back(stInternalSolid, ep);
                }
                
#ifdef DEBUG_BRIDGE_OVER_INFILL
                debug_draw("Aensuring_" + std::to_string(reinterpret_cast<uint64_t>(&region)), to_polylines(additional_ensuring),
                           to_polylines(near_perimeters), to_polylines(to_polygons(internal_infills)),
                           to_polylines(to_polygons(internal_solids)));
                debug_draw("Aensuring_" + std::to_string(reinterpret_cast<uint64_t>(&region)) + "_new", to_polylines(additional_ensuring),
                           to_polylines(near_perimeters), to_polylines(to_polygons(new_internal_infills)),
                           to_polylines(to_polygons(new_internal_solids)));
#endif

                region->fill_surfaces.remove_types({stInternalSolid, stInternal});
                region->fill_surfaces.append(new_surfaces);
            }
        }
    });
    
    // ======================================================================================================================================
    // === ORCA: Create a second internal bridge layer above the first bridge layer. ========================================================
    // ======================================================================================================================================
    if ( this->m_config.enable_extra_bridge_layer == eblApplyToAll || this->m_config.enable_extra_bridge_layer == eblInternalBridgeOnly) {
        // Iteration lidx reads layer lidx and rewrites layer lidx+1, so rewriting in place raced with iteration lidx+1
        // reading the same fill_surfaces on another thread. The rewritten layers go to this buffer (one Surfaces per
        // layer region) and are swapped in after the loop. Nothing a rewrite reads can change under it: it only splits
        // stInternal / stInternalSolid surfaces and keeps every stInternalBridge surface, in order, so this is what a
        // serial run produces.
        std::vector<std::vector<Surfaces>> rewritten(this->layers().size());
        // Guard against size_t underflow when the object has 0 or 1 layers — there is
        // no "layer above" to receive an extra bridge, so the whole pass is a no-op.
        const size_t last = (this->layers().size() < 2) ? 0 : this->layers().size() - 1;
        // Process layers in parallel up to second-to-last
        tbb::parallel_for( tbb::blocked_range<size_t>(0, last), [this, &rewritten](const tbb::blocked_range<size_t>& r) {
            for (size_t lidx = r.begin(); lidx < r.end(); ++lidx)
            {
                Layer* layer = this->get_layer(lidx);
                
                // (A) Gather internal bridging surfaces in the current layer
                ExPolygons bridging_current_layer;
                double bridging_angle_current = 0.0;
                
                bool found_any_bridge = false;
                float offset_distance = 0.0f;
                
                // Pick a region from which to retrieve the flow width
                if (!layer->regions().empty())
                    offset_distance = layer->regions().front()->flow(frSolidInfill).scaled_width();
                
                for (LayerRegion *region : layer->regions()) {
                    for (const Surface &surf : region->fill_surfaces.surfaces) {
                        if (surf.surface_type == stInternalBridge) {
                            bridging_current_layer.push_back(surf.expolygon);
                            bridging_angle_current = surf.bridge_angle; // Store the last bridging angle of the current print object
                            found_any_bridge = true;
                        }
                    }
                }
                
                // If no bridging in this layer, continue with the next
                if (!found_any_bridge || bridging_current_layer.empty())
                    continue;
                
                // (B) Shrink-expand to remove trivial bridging areas
                bridging_current_layer = offset_ex( shrink_ex(bridging_current_layer, offset_distance), offset_distance );
                
                if (bridging_current_layer.empty())
                    continue;  // all bridging was trivial, continue with the next layer
                
                // (C) If there is a next layer, identify overlapping stInternal & stInternalSolid areas and convert the overlap to stSecondInternalBridge
                if (lidx + 1 < this->layers().size()) {
                    Layer* next_layer = this->get_layer(lidx + 1);
                    
                    // second bridging angle is 90 degrees offset
                    double bridging_angle_second = bridging_angle_current + M_PI / 2.0;
                    
                    // Union the bridging polygons
                    ExPolygons bridging_union = union_safety_offset_ex(bridging_current_layer);
                    
                    std::vector<Surfaces> &next_rewritten = rewritten[lidx + 1];
                    next_rewritten.reserve(next_layer->regions().size());
                    for (const LayerRegion *next_region : next_layer->regions()) {
                        Surfaces next_new_surfaces;
                        Surfaces keep_surfaces;
                        
                        // 1) Do not modify (keep) anything that isn't stInternal or stInternalSolid
                        for (const Surface &s : next_region->fill_surfaces.surfaces) {
                            if ( (s.surface_type != stInternal) &&  (s.surface_type != stInternalSolid)) {
                                keep_surfaces.push_back(s);
                            }
                        }
                        
                        // 2) For stInternal & stInternalSolid surfaces, check if they overlap bridging_union
                        // 2a) Gather the next internal stInternalSolid surfaces first
                        SurfacesPtr next_internals = next_region->fill_surfaces.filter_by_types({ stInternal, stInternalSolid });
                        
                        // 2b) For every collected next stInternalSolid surface
                        for (const Surface *s : next_internals) {
                            // Intersect it with the current layer bridging polygons
                            ExPolygons overlap = intersection_ex( s->expolygon, bridging_union, ApplySafetyOffset::Yes );
                            
                            // Shrink + expand to remove trivial polygons
                            overlap = offset_ex(shrink_ex(overlap, offset_distance), offset_distance);
                            
                            // Overlapping portion found -> this will become the second internal bridge
                            if (!overlap.empty()) {
                                // Create second bridge surface
                                Surface tmp{*s, {}};
                                tmp.surface_type = stSecondInternalBridge;
                                tmp.bridge_angle = bridging_angle_second;
                                
                                // Insert bridging polygons
                                for (const ExPolygon &ep : overlap) {
                                    next_new_surfaces.emplace_back(tmp, ep);
                                }
                                
                                // Calculate leftover polygons = s->expolygon - the second bridge made above.
                                // Everything of the surface that is not second bridge stays what it was. The leftover
                                // used to be s->expolygon - bridging_union put through the same shrink + expand as the
                                // bridge: that sieve is for bridges too small to matter, and on the leftover it dropped
                                // whatever was narrower than two lines from the layer, with nothing printed in its
                                // place. So did taking bridging_union off, for the overlap the sieve had refused.
                                ExPolygons leftover = diff_ex(s->expolygon, overlap, ApplySafetyOffset::Yes);

                                // Leftover polygons exist. Add them to the new surface maintaining their original attributes
                                if (!leftover.empty()) {
                                    ExPolygons unified_leftover = union_safety_offset_ex(leftover);
                                    for (const ExPolygon &ep : unified_leftover) {
                                        // keep same type / angle as original
                                        Surface leftover_surf{*s, {}};
                                        leftover_surf.surface_type = s->surface_type;
                                        leftover_surf.bridge_angle = s->bridge_angle;
                                        next_new_surfaces.emplace_back(leftover_surf, ep);
                                    }
                                }
                            }
                            else { // No overlapping portion found
                                // keep the surface intact
                                keep_surfaces.push_back(*s);
                            }
                        }
                        
                        // 3) Rebuild next_region surfaces (applied after the loop)
                        append(keep_surfaces, std::move(next_new_surfaces));
                        next_rewritten.emplace_back(std::move(keep_surfaces));
                    } // end for next_layer->regions
                } // end if next layer
            }
        }); // end parallel_for
        for (size_t lidx = 0; lidx < rewritten.size(); ++lidx) {
            std::vector<Surfaces> &layer_rewritten = rewritten[lidx];
            if (layer_rewritten.empty())
                continue;
            Layer *layer = this->get_layer(lidx);
            assert(layer_rewritten.size() == layer->regions().size());
            for (size_t region_idx = 0; region_idx < layer_rewritten.size(); ++region_idx)
                layer->regions()[region_idx]->fill_surfaces.surfaces = std::move(layer_rewritten[region_idx]);
        }
        
        // =================================================================================================================
        // === ORCA: Interim workaround - for now the new stSecondInternalBridge surfaces are re-classified  ===============
        // === back to an internal bridge. As a starting point, this improves bridging reliability as it extrudes ==========
        // === two external bridge layers. However, TODO: Implement a new surface type throughout the codebase =============
        // =================================================================================================================
        for (size_t lidx = 0; lidx < this->layers().size(); ++lidx) {
            Layer* layer = this->get_layer(lidx);
            for (LayerRegion* region : layer->regions()) {
                for (Surface &surf : region->fill_surfaces.surfaces) {
                    if (surf.surface_type == stSecondInternalBridge) {
                        surf.surface_type = stInternalBridge;
                    }
                }
            }
        }
    }
    // ===========================================================================================
    // === ORCA: End of second bridging pass =====================================================
    // ===========================================================================================

    BOOST_LOG_TRIVIAL(info) << "Bridge over infill - End" << log_memory_info();

} // void PrintObject::bridge_over_infill()

// Clamp extruder IDs that exceed the total number of available filaments
// (physical + virtual/mixed) back to the default extruder.
static void clamp_exturder_to_default(ConfigOptionInt &opt, size_t num_total_filaments)
{
    if (opt.value > (int)num_total_filaments)
        // assign the default extruder
        opt.value = 1;
}

PrintObjectConfig PrintObject::object_config_from_model_object(const PrintObjectConfig &default_object_config, const ModelObject &object, size_t num_extruders)
{
    PrintObjectConfig config = default_object_config;
    {
        DynamicPrintConfig src_normalized(object.config.get());
        src_normalized.normalize_fdm();
        config.apply(src_normalized, true);
    }
    // Clamp invalid extruders to the default extruder (with index 1).
    clamp_exturder_to_default(config.support_filament,           num_extruders);
    clamp_exturder_to_default(config.support_interface_filament, num_extruders);
    // Orca #17655: a brim filament that is gone falls back to Default (0), not to filament 1.
    if (config.brim_filament_id.value > (int)num_extruders || config.brim_filament_id.value < 0)
        config.brim_filament_id.value = 0;
    // EdgeSlicer print modes: Single / Copy / Mirror print everything with one filament (no-op otherwise).
    force_print_mode_filaments(config);
    // Ultra (support groups): support_top_z_distance is object-wide behaviour - it decides
    // SlicingParameters::zero_gap_interface_top and _bottom (Slicing.cpp), bottom surface classification in
    // detect_surfaces_type, and the organic-tree soluble static (TreeSupport3D.cpp). A per-part
    // value cannot be honoured, so the strictest group wins: any group asking for a soluble
    // interface makes the whole object soluble. No group -> no change, so this is a no-op for
    // every project that carries no support_group data.
    // It also routes through the EXISTING invalidation path: PrintApply.cpp recomputes this
    // config and diffs it against the live PrintObject::config(), so flipping a group's Z gap
    // forces posSlice through the support_top_z_distance entry of
    // invalidate_state_by_config_options.
    // docs/superpowers/plans/2026-09-02-support-sets-and-groups.md 3.6.
    if (PrintObject::support_groups_want_soluble(object))
        config.support_top_z_distance.value = 0.;
    // Per-nozzle process P2: the support width of the support filament's nozzle process (no-op without one).
    // A support width set on the object still wins.
    // P6: nor does a line_width set on the object when the plate's support width is 0 (= line_width).
    if (!config.nozzle_support_line_width.values.empty() && object.config.get().option("support_line_width") == nullptr &&
        !(object.config.get().option("line_width") != nullptr && config.support_line_width.value == 0.))
        stamp_nozzle_line_widths(config);
    return config;
}

bool PrintObject::support_groups_want_soluble(const ModelObject &object)
{
    for (const ModelVolume *volume : object.volumes) {
        if (volume == nullptr || ! volume->is_model_part())
            continue;
        const ConfigOption *opt = volume->config.option("support_top_z_distance");
        if (opt != nullptr && opt->getFloat() < EPSILON)
            return true;
    }
    return false;
}

std::vector<PrintObject::SupportGroup> PrintObject::support_groups() const
{
    std::vector<SupportGroup> groups;
    // Group 0 is always the default group, even when no part resolves to it, so downstream code
    // can address it unconditionally.
    groups.push_back(SupportGroup{ std::string(), m_config, {}, {}, {} });

    const ModelObject *object = this->model_object();
    if (object == nullptr)
        return groups;

    const std::vector<std::string> &keys = Slic3r::part_support_keys();
    for (const ModelVolume *volume : object->volumes) {
        // Real parts carry a group, and so does a plain modifier with a support_group label
        // (modifier support groups, D8). An enforcer / blocker / negative volume never does.
        if (volume == nullptr || ! volume_carries_support_group(*volume))
            continue;
        const bool is_modifier = ! volume->is_model_part();

        PrintObjectConfig cfg = m_config;
        const DynamicPrintConfig &vol_cfg = volume->config.get();
        for (const std::string &key : keys)
            if (const ConfigOption *opt = vol_cfg.option(key); opt != nullptr)
                if (ConfigOption *mine = cfg.option(key, false); mine != nullptr)
                    mine->set(opt);
        // Modifier support groups, D1(a): a modifier group never changes the object's top Z
        // distance. The gap is object-wide (see object_config_from_model_object), and a group
        // asking for 0 mm over a modifier's patch would otherwise force 0 mm on the whole object
        // or - pinned here - be a state no per-group code was checked against. So the modifier
        // group prints at the object's gap; support_groups_want_soluble() stays parts-only.
        // PR 5: except a 0 mm gap where support_group_fill_zero_gap() can honour it.
        if (is_modifier && ! this->support_group_honours_zero_gap(*volume))
            cfg.support_top_z_distance.value = m_config.support_top_z_distance.value;
        // EdgeSlicer print modes: Single / Copy / Mirror print with one filament, so a group never pins its own
        // interface filament (it would put a second filament, and a tool change, into SupportLayer::interface_by_extruder).
        if (this->print_mode_forced())
            cfg.support_interface_filament.value = m_config.support_interface_filament.value;

        std::string name;
        if (const ConfigOption *opt = vol_cfg.option("support_group"); opt != nullptr)
            name = opt->serialize();

        // Group by resolved config, never by name. Two differently named groups with identical
        // settings collapse into one, and a group equal to the object's own collapses into the
        // default group - which is what keeps K == 1 for every existing project.
        size_t found = size_t(-1);
        for (size_t g = 0; g < groups.size(); ++ g)
            if (groups[g].config.diff(cfg).empty()) {
                found = g;
                break;
            }
        if (found == size_t(-1)) {
            groups.push_back(SupportGroup{ name, cfg, {}, {}, {} });
            found = groups.size() - 1;
        }
        (is_modifier ? groups[found].modifier_volumes : groups[found].volumes).push_back(volume);
        // The group's name is the first non-empty one seen among its members (3.4 step 3), the
        // default group included: two differently named parts whose values both match the
        // object's collapse into group 0 and it takes the first of their names.
        if (groups[found].name.empty() && ! name.empty())
            groups[found].name = name;
    }
    return groups;
}

void PrintObject::support_group_masks(std::vector<SupportGroup> &groups) const
{
    // Off mode: a single group means today's code path, and today's code path slices nothing
    // extra. This early return is what keeps the mask machinery free for every existing project.
    if (groups.size() <= 1)
        return;

    const size_t num_layers = this->layers().size();
    // EVERY group, group 0 included, owns exactly its own volumes' footprint - which is what
    // SupportGroup::mask is documented to be (Print.hpp).
    //
    // Group 0's mask used to be the COMPLEMENT (all model parts minus the other groups) on the
    // theory that the K masks then partitioned the footprint with no gap. They do not have to:
    // group 0 is the complement at CLAIM level (support_group_piece() gives it whatever the other
    // groups' claims leave of a shared polygon), so nothing downstream needed the complement, and
    // in fact nothing ever read mask[0]. Its own footprint is worth much more, because
    // support_group_claims() uses it to stop one group's (deliberately wide) claim from reaching
    // across a neighbouring part and taking the contacts that belong to it.
    // docs/superpowers/plans/2026-09-02-support-sets-and-groups.md 2c.
    for (size_t g = 0; g < groups.size(); ++ g) {
        groups[g].mask = this->slice_volumes_at_layers(groups[g].volumes);
        groups[g].mask.resize(num_layers);
    }
}

bool PrintObject::has_support_group_interface_filament() const
{
    return ! this->support_group_interface_extruders().empty();
}

bool PrintObject::has_support_group_interface_layer_override() const
{
    const ModelObject *object = this->model_object();
    if (object == nullptr)
        return false;
    // -1 in support_interface_bottom_layers means "same as top", so resolve before comparing.
    auto resolved_bottom = [](int bottom, int top) { return bottom < 0 ? std::max(0, top) : bottom; };
    const int object_top    = m_config.support_interface_top_layers.value;
    const int object_bottom = resolved_bottom(m_config.support_interface_bottom_layers.value, object_top);
    for (const ModelVolume *volume : object->volumes) {
        if (volume == nullptr || ! volume_carries_support_group(*volume))
            continue;
        int top = object_top;
        if (const ConfigOption *opt = volume->config.option("support_interface_top_layers"); opt != nullptr)
            top = opt->getInt();
        int bottom = m_config.support_interface_bottom_layers.value;
        if (const ConfigOption *opt = volume->config.option("support_interface_bottom_layers"); opt != nullptr)
            bottom = opt->getInt();
        // Only a group asking for MORE layers than the object loses anything on a classic tree
        // (the roof is built with the object's count); a group asking for fewer just gets the
        // object's, which is what it would get anyway. Saying it for every difference made the
        // notice fire on nearly every classic-tree slice with a set applied (2026-09-05).
        if (top > object_top || resolved_bottom(bottom, top) > object_bottom)
            return true;
    }
    return false;
}

// Ultra (support groups, Stage 5): plan 3.6 forces m_config.support_top_z_distance to 0 inside
// object_config_from_model_object, so by the time anything can look the object's own value is
// already gone. Recompute it the way that function computes it - the print's default object
// config plus the ModelObject's own overrides - but WITHOUT the group rule, and say nothing when
// the user asked for a soluble interface themselves.
std::string PrintObject::support_group_soluble_name() const
{
    const ModelObject *object = this->model_object();
    if (object == nullptr || m_print == nullptr)
        return std::string();
    double own = m_print->default_object_config().support_top_z_distance.value;
    {
        DynamicPrintConfig src_normalized(object->config.get());
        src_normalized.normalize_fdm();
        if (const ConfigOption *opt = src_normalized.option("support_top_z_distance"); opt != nullptr)
            own = opt->getFloat();
    }
    if (own <= 0.)
        return std::string();
    for (const ModelVolume *volume : object->volumes) {
        if (volume == nullptr || ! volume->is_model_part())
            continue;
        const ConfigOption *gap = volume->config.option("support_top_z_distance");
        if (gap == nullptr || gap->getFloat() > 0.)
            continue;
        std::string name;
        if (const ConfigOption *n = volume->config.option("support_group"); n != nullptr)
            name = n->serialize();
        return name.empty() ? volume->name : name;
    }
    return std::string();
}

std::vector<unsigned int> PrintObject::support_group_interface_extruders_other_nozzle() const
{
    std::vector<unsigned int> out;
    if (m_print == nullptr)
        return out;
    const ConfigOptionFloats &nozzles = m_print->config().nozzle_diameter;
    // Exactly the expression support_material_interface_flow() uses to pick the nozzle the
    // object's own support interface is extruded with (Flow.cpp), so "different" here means
    // "a different interface flow width", which is what R3.4 is about.
    const double object_nozzle = nozzles.get_at(m_config.support_interface_filament.value - 1);
    for (unsigned int extruder : this->support_group_interface_extruders())
        if (std::abs(nozzles.get_at(extruder) - object_nozzle) > EPSILON)
            out.push_back(extruder);
    return out;
}

std::vector<int> PrintObject::support_group_unresolvable_interface_filaments() const
{
    std::vector<int> out;
    const ModelObject *object = this->model_object();
    if (object == nullptr || m_print == nullptr)
        return out;
    // The same count object_config_from_model_object clamps against (PrintApply.cpp passes
    // m_config.filament_diameter.size()). A volume's slot is NOT clamped - the group resolver
    // copies it raw - so an out-of-range slot travels through the whole generator, which is
    // exactly the case 2c's hardware pass left for this stage to report.
    const int num_filaments = int(m_print->config().filament_diameter.size());
    for (const ModelVolume *volume : object->volumes) {
        if (volume == nullptr || ! volume_carries_support_group(*volume))
            continue;
        if (const ConfigOption *opt = volume->config.option("support_interface_filament"); opt != nullptr)
            if (int slot = opt->getInt(); slot > num_filaments)
                out.push_back(slot);
    }
    sort_remove_duplicates(out);
    return out;
}

// The display name of a labelled modifier: its group label, or the volume's own name.
static std::string support_group_volume_label(const ModelVolume &volume)
{
    std::string name;
    if (const ConfigOption *opt = volume.config.option("support_group"); opt != nullptr)
        name = opt->serialize();
    return name.empty() ? volume.name : volume.name + " (" + name + ")";
}

std::vector<std::string> PrintObject::support_group_modifier_gap_names() const
{
    std::vector<std::string> out;
    const ModelObject *object = this->model_object();
    if (object == nullptr || ! this->has_support())
        return out;
    // m_config is the EFFECTIVE gap - a soluble part group may already have forced it to 0 - and
    // it is what the modifier group prints at (support_groups(), D1(a)).
    const double gap = m_config.support_top_z_distance.value;
    for (const ModelVolume *volume : object->volumes) {
        if (volume == nullptr || volume->is_model_part() || ! volume_carries_support_group(*volume))
            continue;
        // PR 5: a 0 mm modifier group on normal supports or an organic tree gets its own gap.
        if (this->support_group_honours_zero_gap(*volume))
            continue;
        if (const ConfigOption *opt = volume->config.option("support_top_z_distance"); opt != nullptr &&
            std::abs(opt->getFloat() - gap) > EPSILON)
            out.emplace_back(support_group_volume_label(*volume));
    }
    return out;
}

bool PrintObject::support_group_zero_gap_supported() const
{
    if (! this->has_support() || m_config.support_top_z_distance.value < EPSILON)
        return false;
    if (! is_tree(m_config.support_type.value))
        return true;
    // The same style resolution as the classic-tree notice above: only the organic generator
    // builds its roof through the per-group interface stage the 0 mm slabs are added after.
    const auto style = m_config.support_style.value;
    return ! (style == smsTreeSlim || style == smsTreeStrong || style == smsTreeHybrid);
}

bool PrintObject::support_group_honours_zero_gap(const ModelVolume &volume) const
{
    if (volume.is_model_part() || ! volume_carries_support_group(volume))
        return false;
    const ConfigOption *opt = volume.config.option("support_top_z_distance");
    return opt != nullptr && opt->getFloat() < EPSILON && this->support_group_zero_gap_supported();
}

std::vector<Polygons> PrintObject::support_group_zero_gap_bottom_areas() const
{
    std::vector<Polygons> out;
    const ModelObject *object = this->model_object();
    if (object == nullptr || ! is_auto(m_config.support_type.value))
        return out;
    std::vector<const ModelVolume*> volumes;
    for (const ModelVolume *volume : object->volumes) {
        if (volume == nullptr || ! this->support_group_honours_zero_gap(*volume))
            continue;
        // detect_surfaces_type's object-wide 0 mm rule, read with the group's own values.
        if (m_config.support_type.value == stNormalAuto) {
            if (m_config.bridge_no_support.value)
                continue;
        } else {
            int top = m_config.support_interface_top_layers.value;
            if (const ConfigOption *opt = volume->config.option("support_interface_top_layers"); opt != nullptr)
                top = opt->getInt();
            if (top <= 0 || m_config.max_bridge_length.value != 0 || m_config.support_critical_regions_only.value)
                continue;
        }
        volumes.push_back(volume);
    }
    if (volumes.empty())
        return out;
    const std::vector<Polygons> slices = this->slice_volumes_at_layers(volumes);
    out.assign(m_layers.size(), Polygons());
    for (size_t i = 0; i < m_layers.size() && i < slices.size(); ++ i)
        // The modifier claims a surface it covers, or whose interface it covers just below (D2).
        out[i] = i > 0 ? union_(slices[i], slices[i - 1]) : slices[i];
    return out;
}

std::vector<int> PrintObject::support_group_interface_filaments_layer_height() const
{
    std::vector<int> out;
    if (m_print == nullptr || ! this->has_support())
        return out;
    const double layer_height = m_config.layer_height.value;
    for (unsigned int extruder : this->support_group_interface_extruders()) {
        // The same window the multi-diameter support merge sizes a roof slab with
        // (SupportMergePlan.cpp, make_candidate): the nozzle's diameter window narrowed by the
        // printer's min/max layer height where they describe that nozzle.
        const AdaptiveLayerHeightRange window = adaptive_layer_height_range_for_filament(m_print->config(), extruder + 1);
        if (window.max_height > EPSILON && ! window.contains(layer_height))
            out.push_back(int(extruder + 1));
    }
    return out;
}

std::vector<std::string> PrintObject::support_group_idle_modifier_names() const
{
    std::vector<std::string> out;
    const ModelObject *object = this->model_object();
    if (object == nullptr)
        return out;
    std::vector<const ModelVolume*> labelled;
    for (const ModelVolume *volume : object->volumes)
        if (volume != nullptr && ! volume->is_model_part() && volume_carries_support_group(*volume))
            labelled.emplace_back(volume);
    if (labelled.empty())
        return out;
    if (this->has_support()) {
        // A single group: the modifier's values equal the object's, so there is nothing to split
        // and nothing to say here (the menu shows that group as the object's own).
        if (! m_support_group_modifiers_checked && this->support_groups().size() <= 1)
            return out;
        for (const ModelVolume *volume : labelled)
            if (std::find(m_support_group_modifiers_with_interface.begin(), m_support_group_modifiers_with_interface.end(), volume) ==
                m_support_group_modifiers_with_interface.end())
                out.emplace_back(support_group_volume_label(*volume));
    } else {
        for (const ModelVolume *volume : labelled)
            out.emplace_back(support_group_volume_label(*volume));
    }
    return out;
}

std::vector<unsigned int> PrintObject::support_group_interface_extruders() const
{
    const ModelObject *object = this->model_object();
    // Print modes: one filament, no group interface filament (see support_groups()).
    if (object == nullptr || this->print_mode_forced())
        return {};
    return support_group_interface_extruders(*object, m_config.support_interface_filament.value);
}

bool PrintObject::print_mode_forced() const
{
    return m_print != nullptr && m_print->print_mode().forced();
}

std::vector<unsigned int> PrintObject::support_group_interface_extruders(const ModelObject &object, int object_interface_filament,
                                                                         unsigned int num_filaments)
{
    std::vector<unsigned int> out;
    for (const ModelVolume *volume : object.volumes) {
        if (volume == nullptr || ! volume_carries_support_group(*volume))
            continue;
        if (const ConfigOption *opt = volume->config.option("support_interface_filament"); opt != nullptr)
            if (int slot = opt->getInt(); slot != 0 && slot != object_interface_filament && unsigned(slot) <= num_filaments)
                out.push_back(unsigned(slot - 1));
    }
    sort_remove_duplicates(out);
    return out;
}

bool PrintObject::volume_carries_support_group(const ModelVolume &volume)
{
    if (volume.is_model_part())
        return true;
    if (! volume.is_modifier())
        return false;
    const auto *label = dynamic_cast<const ConfigOptionString*>(volume.config.option("support_group"));
    return label != nullptr && ! label->value.empty();
}

const std::string                                                    key_extruder { "extruder" };
static constexpr const std::initializer_list<const std::string_view> keys_extruders { "sparse_infill_filament"sv, "solid_infill_filament"sv, "wall_filament"sv };

static void apply_to_print_region_config(PrintRegionConfig &out, const DynamicPrintConfig &in)
{
    // 1) Copy the "extruder key to sparse_infill_filament and wall_filament.
    auto *opt_extruder = in.opt<ConfigOptionInt>(key_extruder);
    if (opt_extruder)
        if (int extruder = opt_extruder->value; extruder != 0) {
            // Not a default extruder.
            out.sparse_infill_filament.value = extruder;
            out.solid_infill_filament.value  = extruder;
            out.wall_filament.value          = extruder;
            // Ultra: outer walls follow the assigned extruder too, unless specifically
            // overridden below (0 = follow wall_filament).
            out.outer_wall_filament.value    = 0;
            // EdgeSlicer surface filaments: the top and bottom skins follow the outer wall again (0),
            // so an object assigned to a filament prints all of its visible faces with it.
            out.top_surface_filament.value    = 0;
            out.bottom_surface_filament.value = 0;
            out.ironing_filament.value        = 0;
        }
    // 2) Copy the rest of the values.
    for (auto it = in.cbegin(); it != in.cend(); ++ it)
        if (it->first != key_extruder)
            if (ConfigOption* my_opt = out.option(it->first, false); my_opt != nullptr) {
                if (one_of(it->first, keys_extruders)) {
                    // Ignore "default" extruders.
                    int extruder = static_cast<const ConfigOptionInt*>(it->second.get())->value;
                    if (extruder > 0)
                        my_opt->setInt(extruder);
                } else
                    my_opt->set(it->second.get());
            }
}

// The feature filament keys a non-zero "extruder" resets in apply_to_print_region_config().
static constexpr const std::initializer_list<const std::string_view> keys_feature_filaments {
    "wall_filament"sv, "outer_wall_filament"sv, "sparse_infill_filament"sv, "solid_infill_filament"sv,
    "top_surface_filament"sv, "bottom_surface_filament"sv, "ironing_filament"sv };

// Filament for Features set on an object applies to every part of it (owner 2026-12-12). A part's own
// "extruder" (the filament of the part, which a multi-part object always carries per part, and which a
// single part carries in a session until the project is saved and reloaded) used to reset every feature
// filament the object had just chosen, so walls / infill set on an assembly never reached the G-code.
// Precedence now: process < object "extruder" < object feature keys; a part's "extruder" only fills the
// features its object leaves unset; the part's own feature keys win over all of them. Modifiers and
// height ranges keep their "extruder" overriding everything below them.
static void keep_object_feature_filaments(PrintRegionConfig &out, const DynamicPrintConfig &object_config,
                                          std::initializer_list<const DynamicPrintConfig *> part_configs)
{
    bool part_sets_extruder = false;
    for (const DynamicPrintConfig *cfg : part_configs)
        if (cfg != nullptr)
            if (const auto *opt = cfg->opt<ConfigOptionInt>(key_extruder); opt != nullptr && opt->value != 0)
                part_sets_extruder = true;
    if (! part_sets_extruder)
        return;
    for (const std::string_view key_view : keys_feature_filaments) {
        const std::string key(key_view);
        const auto *opt = object_config.opt<ConfigOptionInt>(key);
        if (opt == nullptr)
            continue;
        // As apply_to_print_region_config(): 0 is "default" for these, and is not a choice.
        if (one_of(key, keys_extruders) && opt->value <= 0)
            continue;
        bool part_sets_key = false;
        // Any value the part sets counts, Default (0) included: a part's Default drops the object's choice and
        // the part's filament prints the feature (has_explicit_sparse_infill_filament(), PrintApply.cpp, agrees).
        for (const DynamicPrintConfig *cfg : part_configs)
            if (cfg != nullptr && cfg->has(key))
                part_sets_key = true;
        if (part_sets_key)
            continue;
        if (ConfigOption *dst = out.option(key, false); dst != nullptr)
            dst->setInt(opt->value);
    }
}

// A modifier is only able to change the slice if PrintApply gave it a PrintRegion distinct from
// its parent's. That is exactly the test the region builder itself applies
// (generate_print_object_regions(), PrintApply.cpp): it creates a new region for a modifier only
// when `region_config_from_model_volume(parent_config, ...) != parent_config`, and otherwise
// stores the modifier as an alias pointing at the parent's own region. So rather than re-deriving
// "does this modifier do anything", both collectors below just read the built regions back.
std::vector<std::string> PrintObject::modifiers_without_overrides() const
{
    std::vector<std::string> out;
    if (m_shared_regions == nullptr || this->model_object() == nullptr)
        return out;
    for (const ModelVolume *volume : this->model_object()->volumes) {
        if (volume == nullptr || ! volume->is_modifier())
            continue;
        // Modifier support groups: a labelled modifier acts on the support interface, which no
        // PrintRegion describes, so "changes no settings" would be wrong for it.
        if (volume_carries_support_group(*volume))
            continue;
        bool seen = false;     // got a region somewhere
        bool effective = false; // ... and at least one of them differs from its parent's
        for (const PrintObjectRegions::LayerRangeRegions &layer_range : m_shared_regions->layer_ranges)
            for (const PrintObjectRegions::VolumeRegion &region : layer_range.volume_regions)
                if (region.model_volume == volume) {
                    seen = true;
                    // An alias region shares the parent's PrintRegion pointer outright; a real
                    // override gets its own. Compare the pointers, which is what the builder set.
                    if (region.parent >= 0 && region.region != layer_range.volume_regions[region.parent].region)
                        effective = true;
                }
        if (seen && ! effective)
            out.emplace_back(volume->name);
    }
    return out;
}

ModifierPaintNote classify_modifier_paint_note(bool region_is_alias, bool sets_filament, bool filament_differs, bool overlaps_painted,
                                               bool overrides_paint)
{
    // With Override paint on the paint does not shadow the modifier, so neither note applies. (On an
    // unpainted part the flag is dropped and an otherwise inert modifier still gets the plain notice.)
    if (! overlaps_painted || ! sets_filament || overrides_paint)
        return ModifierPaintNote::None;
    if (region_is_alias)
        return ModifierPaintNote::SameFilamentPainted;
    return filament_differs ? ModifierPaintNote::FilamentOverriddenByPaint : ModifierPaintNote::None;
}

PrintObject::ModifierPaintNotes PrintObject::modifier_paint_notes() const
{
    ModifierPaintNotes out;
    // Painting only exists as a concept with several filaments.
    if (m_shared_regions == nullptr || this->model_object() == nullptr || m_print->config().filament_diameter.size() < 2)
        return out;
    for (const ModelVolume *volume : this->model_object()->volumes) {
        if (volume == nullptr || ! volume->is_modifier())
            continue;
        if (! model_volume_sets_filament(*volume))
            continue;
        bool seen = false, effective = false, differs = false, overlaps_painted = false;
        for (const PrintObjectRegions::LayerRangeRegions &layer_range : m_shared_regions->layer_ranges)
            for (const PrintObjectRegions::VolumeRegion &region : layer_range.volume_regions)
                if (region.model_volume == volume && region.parent >= 0) {
                    seen = true;
                    const PrintObjectRegions::VolumeRegion &parent = layer_range.volume_regions[region.parent];
                    if (parent.model_volume != nullptr && parent.model_volume->is_mm_painted())
                        overlaps_painted = true;
                    if (region.region != parent.region) {
                        effective = true;
                        if (region.region != nullptr && parent.region != nullptr) {
                            const PrintRegionConfig &a = region.region->config(), &b = parent.region->config();
                            if (a.wall_filament != b.wall_filament || a.outer_wall_filament != b.outer_wall_filament ||
                                a.sparse_infill_filament != b.sparse_infill_filament || a.solid_infill_filament != b.solid_infill_filament)
                                differs = true;
                        }
                    }
                }
        if (! seen)
            continue;
        switch (classify_modifier_paint_note(! effective, true, differs, overlaps_painted, model_volume_overrides_paint(*volume))) {
        case ModifierPaintNote::SameFilamentPainted:       out.same_filament_painted.emplace_back(volume->name); break;
        case ModifierPaintNote::FilamentOverriddenByPaint: out.filament_overridden.emplace_back(volume->name);   break;
        default: break;
        }
    }
    return out;
}

std::vector<std::string> PrintObject::modifiers_without_parent() const
{
    std::vector<std::string> out;
    if (m_shared_regions == nullptr || this->model_object() == nullptr)
        return out;
    for (const ModelVolume *volume : this->model_object()->volumes) {
        if (volume == nullptr || ! volume->is_modifier())
            continue;
        bool seen = false;
        for (const PrintObjectRegions::LayerRangeRegions &layer_range : m_shared_regions->layer_ranges)
            for (const PrintObjectRegions::VolumeRegion &region : layer_range.volume_regions)
                if (region.model_volume == volume)
                    seen = true;
        if (! seen)
            out.emplace_back(volume->name);
    }
    return out;
}

PrintRegionConfig region_config_from_model_volume(const PrintRegionConfig &default_or_parent_region_config, const DynamicPrintConfig *layer_range_config, const ModelVolume &volume, size_t num_extruders)
{
    PrintRegionConfig config = default_or_parent_region_config;
    if (volume.is_model_part()) {
        // default_or_parent_region_config contains the Print's PrintRegionConfig.
        // Override with ModelObject's PrintRegionConfig values.
        apply_to_print_region_config(config, volume.get_object()->config.get());
    } else {
        // default_or_parent_region_config contains parent PrintRegion config, which already contains ModelVolume's config.
    }
    apply_to_print_region_config(config, volume.config.get());
    if (! volume.material_id().empty())
        apply_to_print_region_config(config, volume.material()->config.get());
    if (volume.is_model_part())
        keep_object_feature_filaments(config, volume.get_object()->config.get(),
                                      { &volume.config.get(), volume.material_id().empty() ? nullptr : &volume.material()->config.get() });
    if (layer_range_config != nullptr) {
        // Not applicable to modifiers.
        assert(volume.is_model_part());
    	apply_to_print_region_config(config, *layer_range_config);
    }
    // Clamp invalid extruders to the default extruder (with index 1).
    clamp_exturder_to_default(config.sparse_infill_filament,       num_extruders);
    clamp_exturder_to_default(config.wall_filament,    num_extruders);
    // Ultra: 0 = follow wall_filament, so an out-of-range value falls back to 0, not 1
    if (config.outer_wall_filament.value > (int) num_extruders)
        config.outer_wall_filament.value = 0;
    clamp_exturder_to_default(config.solid_infill_filament, num_extruders);
    // EdgeSlicer surface filaments: 0 = follow the outer wall, so an out-of-range value falls back to 0 too.
    if (config.top_surface_filament.value > (int) num_extruders || config.top_surface_filament.value < 0)
        config.top_surface_filament.value = 0;
    if (config.bottom_surface_filament.value > (int) num_extruders || config.bottom_surface_filament.value < 0)
        config.bottom_surface_filament.value = 0;
    if (config.ironing_filament.value > (int) num_extruders || config.ironing_filament.value < 0)
        config.ironing_filament.value = 0;
    // EdgeSlicer print modes: Single / Copy / Mirror print everything with one filament (no-op otherwise).
    force_print_mode_filaments(config);
    // Per-nozzle process P8: every other region setting from the process of the tool that prints the role (no-op without
    // per-tool processes). A setting made on the object, part, modifier or layer range still wins over the tool's process.
    if (!config.nozzle_region_values.values.empty()) {
        stamp_nozzle_region_values(config);
        auto reapply_region = [&config](const DynamicPrintConfig &src) {
            for (const std::string &key : src.keys())
                if (is_nozzle_region_option(key))
                    if (ConfigOption *dst = config.option(key); dst != nullptr)
                        if (const ConfigOption *opt = src.option(key); opt != nullptr && opt->type() == dst->type())
                            dst->set(opt);
        };
        if (volume.is_model_part())
            reapply_region(volume.get_object()->config.get());
        reapply_region(volume.config.get());
        if (! volume.material_id().empty())
            reapply_region(volume.material()->config.get());
        if (layer_range_config != nullptr)
            reapply_region(*layer_range_config);
    }
    if (config.sparse_infill_density.value < 0.00011f)
        // Switch of infill for very low infill rates, also avoid division by zero in infill generator for these very low rates.
        // See GH issue #5910.
        config.sparse_infill_density.value = 0;
    else
        config.sparse_infill_density.value = std::min(config.sparse_infill_density.value, 100.);
    // A point distance of 0 divides every wall segment forever (infinite loop, then out of memory;
    // Orca #11915 puts the minimum at 0.01). Switch fuzzy skin off for such a region, Disabled rather
    // than None: painted fuzzy skin regions start from this config and turn None into All (#10312),
    // which would bring the zero distance back.
    if (config.fuzzy_skin.value != FuzzySkinType::Disabled_fuzzy && (config.fuzzy_skin_point_distance.value < 0.01 || config.fuzzy_skin_thickness.value < 0.001))
        config.fuzzy_skin.value = FuzzySkinType::Disabled_fuzzy;
    // Per-nozzle process P2: each role's width from the process of the nozzle that prints it (no-op without one).
    // A width set on the object, part, modifier or layer range still wins over the nozzle's process.
    if (!config.nozzle_outer_wall_line_width.values.empty()) {
        const PrintRegionConfig plate = config; // the widths before the stamp
        stamp_nozzle_line_widths(config);
        auto reapply_widths = [&config, &plate](const DynamicPrintConfig &src) {
            // P6: a line_width set on the object or a layer range is what a role left at 0 on the plate means.
            const bool own_line_width = src.option("line_width") != nullptr;
            for (const auto &key : nozzle_line_width_keys()) {
                ConfigOption *dst = config.option(key.second);
                if (dst == nullptr)
                    continue;
                if (const ConfigOption *opt = src.option(key.second); opt != nullptr)
                    dst->set(opt);
                else if (own_line_width && key.second != "bridge_line_width")
                    if (const auto *before = plate.option<ConfigOptionFloatOrPercent>(key.second); before != nullptr && before->value == 0.)
                        dst->set(before);
            }
        };
        reapply_widths(volume.get_object()->config.get());
        reapply_widths(volume.config.get());
        if (! volume.material_id().empty())
            reapply_widths(volume.material()->config.get());
        if (layer_range_config != nullptr)
            reapply_widths(*layer_range_config);
    }
    // Override paint belongs to a modifier that sets a filament: a part (or its object, or a height range
    // modifier) never carries it, and a modifier without a filament of its own keeps what it inherited.
    if (volume.is_model_part())
        config.override_paint.value = false;
    else if (config.override_paint.value != default_or_parent_region_config.override_paint.value && ! model_volume_sets_filament(volume))
        config.override_paint.value = default_or_parent_region_config.override_paint.value;
    return config;
}

bool model_volume_sets_filament(const ModelVolume &volume)
{
    for (const char *key : { "extruder", "wall_filament", "outer_wall_filament", "sparse_infill_filament", "solid_infill_filament",
                             "top_surface_filament", "bottom_surface_filament", "ironing_filament" })
        if (const ConfigOption *opt = volume.config.option(key); opt != nullptr && opt->getInt() > 0)
            return true;
    return false;
}

bool model_volume_overrides_paint(const ModelVolume &volume)
{
    const ConfigOption *opt = volume.config.option("override_paint");
    return volume.is_modifier() && opt != nullptr && opt->getBool() && model_volume_sets_filament(volume);
}

struct POProfiler
{
    uint32_t duration1;
    uint32_t duration2;
};

void PrintObject::generate_support_preview()
{
    POProfiler profiler;

    boost::posix_time::ptime ts1 = boost::posix_time::microsec_clock::local_time();
    this->slice();
    boost::posix_time::ptime ts2 = boost::posix_time::microsec_clock::local_time();
    profiler.duration1 = (ts2 - ts1).total_milliseconds();

    this->generate_support_material();
    boost::posix_time::ptime ts3 = boost::posix_time::microsec_clock::local_time();
    profiler.duration2 = (ts3 - ts2).total_milliseconds();
}

// Edge (support highlight, phase 5): see Print.hpp.
void PrintObject::detect_support_overhangs_only()
{
    // The steps a slice runs before the support step that the detection reads: the slices, and for
    // bridge removal the perimeters and the bottom bridge surfaces of the infill preparation. Always
    // both, so the layers are exactly as the slice has them when its support step starts.
    this->make_perimeters();
    this->prepare_infill();
    this->throw_if_canceled();
    this->clear_support_layers();
    if (m_layers.size() < 2 || ! m_config.enable_support.value)
        return;
    if (is_tree(m_config.support_type.value)) {
        // Every tree style, organic too, detects with TreeSupport::detect_overhangs().
        TreeSupport tree_support(*this, m_slicing_params);
        tree_support.throw_on_cancel = [this]() { this->throw_if_canceled(); };
        tree_support.detect_overhangs();
        this->clear_tree_support_preview_cache();
    } else {
        PrintObjectSupportMaterial support_material(this, m_slicing_params);
        support_material.detect_overhangs_only(*this);
    }
    this->throw_if_canceled();
}

// Edge (support highlight, phase 6): see Print.hpp.
void PrintObject::generate_support_for_preview()
{
    this->clear_support_layers();
    if ((m_config.enable_support.value && m_layers.size() > 1) || (this->has_raft() && ! m_layers.empty()))
        this->_generate_support_material();
    this->clear_tree_support_preview_cache();
    this->throw_if_canceled();
}

double PrintObject::print_z_max() const
{
    return scale_(m_slicing_params.object_print_z_max);
}

std::pair<double, double> PrintObject::model_min_max_z() const
{
    const ModelObject   &object = *this->model_object();
    const ModelInstance *own    = m_instances.empty() ? nullptr : m_instances.front().model_instance;
    // The object's cached value is the first instance's, or all of them together (ModelObject::bounding_box_exact()).
    if (own != nullptr && object.instances.size() > 1) {
        const Eigen::RowVector4d row = own->get_transformation().get_matrix().matrix().row(2);
        for (const ModelInstance *other : object.instances)
            if ((other->get_transformation().get_matrix().matrix().row(2) - row).cwiseAbs().maxCoeff() > 1e-5)
                return object.instance_min_max_z(*own);
    }
    return { object.min_z(), object.max_z() };
}

void PrintObject::update_slicing_parameters()
{
    // Orca: updated function call for XYZ shrinkage compensation
    if (!m_slicing_params.valid) {
          m_slicing_params = SlicingParameters::create_from_config(this->print()->config(), m_config, this->model_min_max_z().second,
                                                                   this->object_extruders(), this->print()->shrinkage_compensation());
      }
}

// Orca: XYZ shrinkage compensation has introduced the const Vec3d &object_shrinkage_compensation parameter to the function below
SlicingParameters PrintObject::slicing_parameters(const DynamicPrintConfig &full_config, const ModelObject &model_object, float object_max_z, const Vec3d &object_shrinkage_compensation)
{
	PrintConfig         print_config;
	PrintObjectConfig   object_config;
	PrintRegionConfig   default_region_config;
	print_config.apply(full_config, true);
	object_config.apply(full_config, true);
	default_region_config.apply(full_config, true);
    // BBS
	size_t              filament_extruders = print_config.filament_diameter.size();
	object_config = object_config_from_model_object(object_config, model_object, filament_extruders);

	std::vector<unsigned int> object_extruders;
	for (const ModelVolume* model_volume : model_object.volumes)
		if (model_volume->is_model_part()) {
			PrintRegion::collect_object_printing_extruders(
				print_config,
				region_config_from_model_volume(default_region_config, nullptr, *model_volume, filament_extruders),
                object_config.brim_type != btNoBrim && object_config.brim_width > 0.,
				object_extruders);
			for (const std::pair<const t_layer_height_range, ModelConfig> &range_and_config : model_object.layer_config_ranges)
				if (range_and_config.second.has("wall_filament") ||
					range_and_config.second.has("sparse_infill_filament") ||
					range_and_config.second.has("solid_infill_filament") ||
					range_and_config.second.has("top_surface_filament") ||
					range_and_config.second.has("bottom_surface_filament") ||
					range_and_config.second.has("ironing_filament"))
					PrintRegion::collect_object_printing_extruders(
						print_config,
						region_config_from_model_volume(default_region_config, &range_and_config.second.get(), *model_volume, filament_extruders),
                        object_config.brim_type != btNoBrim && object_config.brim_width > 0.,
						object_extruders);
		}
    sort_remove_duplicates(object_extruders);
    //FIXME add painting extruders

    if (object_max_z <= 0.f)
        object_max_z = (float)model_object.raw_bounding_box().size().z();
    return SlicingParameters::create_from_config(print_config, object_config, object_max_z, object_extruders, object_shrinkage_compensation);
}

bool PrintObject::is_mm_painted() const
{
    return ! this->print()->print_mode().forced() && this->model_object()->is_mm_painted();
}

// returns 0-based indices of extruders used to print the object (without brim, support and other helper extrusions)
std::vector<unsigned int> PrintObject::object_extruders() const
{
    // EdgeSlicer print modes: Single / Copy / Mirror print the whole object with one filament.
    if (const PrintModeState &mode = this->print()->print_mode(); mode.forced())
        return { unsigned(mode.filament) };
    std::vector<unsigned int> extruders;
    extruders.reserve(this->all_regions().size() * 3);

    //Orca: Collect extruders from all regions.
    for (const PrintRegion &region : this->all_regions())
        region.collect_object_printing_extruders(*this->print(), extruders);

    const ModelObject* mo = this->model_object();
    for (const ModelVolume* mv : mo->volumes) {
        if (mv->is_precise_seam())
            continue; // non-printing helper; get_extruders() also skips these
        std::vector<int> volume_extruders = mv->get_extruders();
        for (int extruder : volume_extruders) {
            assert(extruder > 0);
            extruders.push_back(extruder - 1);
        }
    }
    sort_remove_duplicates(extruders);
    this->print()->mixed_filament_manager().expand_0based_extruder_ids(extruders, this->print()->config().filament_diameter.size());
    return extruders;
}

// Dual-nozzle (H2D / H2C / X2D): which filaments does this object print somewhere a nozzle cannot reach?
// Ported from Bambu Studio's PrintObject::detect_extruder_geometric_unprintables. A layer region counts when
// its walls or its infill touch the bed strip the extruder cannot reach, or sit above the extruder's own
// height limit; the filaments of that region are then unprintable on that extruder. Empty sets for single-nozzle
// machines and for printers that declare no extruder areas (the U1).
std::vector<std::set<int>> PrintObject::detect_extruder_geometric_unprintables() const
{
    const ExtruderAreas areas = m_print->get_extruder_areas();
    std::vector<std::set<int>> result(std::max<size_t>(1, m_print->config().nozzle_diameter.size()));
    if (!areas.multi() || (!areas.has_exclusive_regions() && !areas.has_height_limits()) || areas.count() > result.size())
        return result;

    const int filament_count = int(m_print->config().filament_diameter.size());
    const MixedFilamentManager &mixed = m_print->mixed_filament_manager();
    auto add = [&](std::set<int> &into, int filament_1based) {
        if (filament_1based > 0 && filament_1based <= filament_count) {
            into.insert(filament_1based - 1);
        } else if (filament_1based > filament_count) {
            // A mixed filament prints with its physical components (upstream Orca #16947, for Edge's
            // virtual mixed slots above the real count): those are what cannot leave the nozzle's reach.
            std::vector<int> ids{ filament_1based };
            mixed.expand_virtual_extruder_ids(ids, size_t(filament_count));
            for (int id : ids)
                if (id > 0 && id <= filament_count)
                    into.insert(id - 1);
        }
    };
    // The filaments a region prints with, the same ones Bambu inspects; a mixed filament's virtual slot
    // stands for its components.
    // EdgeSlicer surface filaments: the top / bottom skins and ironing are part of the fills (each with its own
    // filament, fill_filament_source()); they count on the layers whose fills really hold them.
    struct RegionFilaments { int wall; int outer_wall; int solid; int sparse; std::vector<int> surfaces; };
    auto region_filaments = [](const LayerRegion *layerm) {
        const PrintRegionConfig &c = layerm->region().config();
        RegionFilaments out{ c.wall_filament.value, c.outer_wall_filament.value, c.solid_infill_filament.value, c.sparse_infill_filament.value, {} };
        for (const ExtrusionEntity *ee : layerm->fills.entities) {
            const auto *coll = dynamic_cast<const ExtrusionEntityCollection *>(ee);
            if (coll == nullptr || coll->entities.empty())
                continue;
            const ExtrusionRole role = coll->entities.front()->role();
            if (coll->light_wall_band || is_top_surface_filament_role(role) || is_bottom_surface_filament_role(role) || role == erIroning)
                out.surfaces.push_back(fill_filament_source_1based(c, fill_filament_source(c, *coll)));
        }
        return out;
    };
    auto add_walls = [&](std::set<int> &into, const RegionFilaments &f) {
        add(into, f.wall);
        if (f.outer_wall > 0)
            add(into, f.outer_wall);
    };
    auto add_infill = [&](std::set<int> &into, const RegionFilaments &f) {
        add(into, f.solid);
        add(into, f.sparse);
        for (int id : f.surfaces)
            add(into, id);
    };

    // Taller than an extruder can print: every filament printing in the layers above its limit.
    for (size_t e = 0; e < areas.count(); ++e) {
        const double limit = areas.height_limit(e);
        if (limit <= 0.)
            continue;
        for (const Layer *layer : m_layers) {
            if (layer->print_z <= limit + 0.01)
                continue;
            for (const LayerRegion *layerm : layer->regions()) {
                const RegionFilaments f = region_filaments(layerm);
                if (!layerm->fills.entities.empty())
                    add_infill(result[e], f);
                if (!layerm->perimeters.entities.empty())
                    add_walls(result[e], f);
            }
        }
    }

    // Outside the strip an extruder reaches. The strips are plate-local; slices are object-local, so move the
    // strips once per instance instead of every slice into the plate.
    for (const PrintInstance &instance : m_instances) {
        const Point shift = instance.shift_without_plate_offset();
        std::vector<Polygons>    strips(areas.count());
        std::vector<BoundingBox> strip_boxes(areas.count());
        for (size_t e = 0; e < areas.count(); ++e) {
            strips[e] = areas.unprintable[e];
            for (Polygon &p : strips[e])
                p.translate(-shift);
            // Shrink slightly so a slice that only shares an edge with the strip does not count as inside it.
            strips[e]      = shrink(strips[e], float(SCALED_EPSILON));
            strip_boxes[e] = get_extents(strips[e]);
        }

        tbb::spin_mutex                  mutex;
        std::vector<std::set<int>> found(areas.count());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size()), [&](const tbb::blocked_range<size_t> &range) {
            std::vector<std::set<int>> local(areas.count());
            for (size_t li = range.begin(); li < range.end(); ++li) {
                for (const LayerRegion *layerm : m_layers[li]->regions()) {
                    const RegionFilaments f = region_filaments(layerm);
                    const BoundingBox     fill_box = get_extents(layerm->fill_expolygons);
                    for (size_t e = 0; e < areas.count(); ++e) {
                        if (strips[e].empty())
                            continue;
                        bool infill_blocked = false;
                        if (!layerm->fills.entities.empty() && fill_box.overlap(strip_boxes[e]) && !intersection(layerm->fill_expolygons, strips[e]).empty()) {
                            add_infill(local[e], f);
                            infill_blocked = true;
                        }
                        if (layerm->perimeters.entities.empty())
                            continue;
                        if (infill_blocked) {
                            // The walls surround the infill, so they are in the strip too.
                            add_walls(local[e], f);
                            continue;
                        }
                        const ExPolygons walls = diff_ex(layerm->raw_slices, layerm->fill_expolygons);
                        if (get_extents(walls).overlap(strip_boxes[e]) && !intersection(walls, strips[e]).empty())
                            add_walls(local[e], f);
                    }
                }
            }
            tbb::spin_mutex::scoped_lock lock(mutex);
            for (size_t e = 0; e < local.size(); ++e)
                found[e].insert(local[e].begin(), local[e].end());
        });
        for (size_t e = 0; e < found.size(); ++e)
            result[e].insert(found[e].begin(), found[e].end());
    }
    return result;
}

namespace {

struct LayerHeightRangeOverride {
    coordf_t lo { 0.f };
    coordf_t hi { 0.f };
    coordf_t height { 0.f };
};

struct MixedStateZRanges {
    size_t state_id { 0 };
    std::vector<t_layer_height_range> ranges;
};

struct MixedStateCadence {
    size_t state_id { 0 };
    coordf_t height_a { 0.f };
    coordf_t height_b { 0.f };
    std::vector<t_layer_height_range> ranges;
};

static void sort_and_merge_layer_ranges(std::vector<t_layer_height_range> &ranges)
{
    if (ranges.empty())
        return;

    std::sort(ranges.begin(), ranges.end(), [](const t_layer_height_range &a, const t_layer_height_range &b) {
        return a.first < b.first || (a.first == b.first && a.second < b.second);
    });

    std::vector<t_layer_height_range> merged;
    merged.reserve(ranges.size());
    for (const t_layer_height_range &range : ranges) {
        if (range.second <= range.first + EPSILON)
            continue;

        if (merged.empty() || range.first > merged.back().second + EPSILON) {
            merged.emplace_back(range);
        } else {
            merged.back().second = std::max(merged.back().second, range.second);
        }
    }
    ranges = std::move(merged);
}

static std::vector<t_layer_height_range> collect_mixed_painted_z_ranges(const PrintObject &print_object, coordf_t object_height)
{
    std::vector<t_layer_height_range> mixed_ranges;
    const Print *print = print_object.print();
    // Print modes (Single / Copy / Mirror) ignore the paint: no layer heights for it either.
    if (object_height <= EPSILON || print == nullptr || print->print_mode().forced())
        return mixed_ranges;

    const size_t num_physical = print->config().filament_colour.size();
    const size_t num_total    = print->mixed_filament_manager().total_filaments(num_physical);
    if (num_total <= num_physical)
        return mixed_ranges;

    const size_t max_state = std::min(num_total, size_t(EnforcerBlockerType::ExtruderMax));
    std::vector<std::vector<t_layer_height_range>> per_state(max_state + 1);
    const Transform3d object_to_print = print_object.trafo_centered();

    for (const ModelVolume *mv : print_object.model_object()->volumes) {
        if (mv == nullptr || !mv->is_model_part() || mv->mmu_segmentation_facets.empty())
            continue;

        const auto &used_states = mv->mmu_segmentation_facets.get_data().used_states;
        if (used_states.empty())
            continue;

        const Transform3d volume_to_print = object_to_print * mv->get_matrix();
        constexpr coordf_t thin_band = 0.01f;
        for (size_t state_idx = num_physical + 1; state_idx <= max_state; ++state_idx) {
            if (state_idx >= used_states.size() || !used_states[state_idx])
                continue;

            const auto facets = mv->mmu_segmentation_facets.get_facets_strict(*mv, static_cast<EnforcerBlockerType>(state_idx));
            if (facets.indices.empty() || facets.vertices.empty())
                continue;

            auto &state_ranges = per_state[state_idx];
            for (const auto &face : facets.indices) {
                double tri_z_min = DBL_MAX;
                double tri_z_max = -DBL_MAX;
                for (int i = 0; i < 3; ++i) {
                    const size_t vertex_idx = size_t(face[i]);
                    if (vertex_idx >= facets.vertices.size())
                        continue;
                    const Vec3d p = volume_to_print * facets.vertices[vertex_idx].cast<double>();
                    tri_z_min = std::min(tri_z_min, p.z());
                    tri_z_max = std::max(tri_z_max, p.z());
                }

                if (tri_z_min == DBL_MAX || tri_z_max == -DBL_MAX)
                    continue;

                coordf_t lo = std::max<coordf_t>(0.f, coordf_t(tri_z_min));
                coordf_t hi = std::min<coordf_t>(object_height, coordf_t(tri_z_max));
                if (hi <= lo + EPSILON) {
                    const coordf_t center = std::max<coordf_t>(0.f, std::min<coordf_t>(object_height, lo));
                    lo = std::max<coordf_t>(0.f, center - thin_band * 0.5f);
                    hi = std::min<coordf_t>(object_height, center + thin_band * 0.5f);
                }
                if (lo + EPSILON < hi)
                    state_ranges.emplace_back(lo, hi);
            }
        }
    }

    for (size_t state_idx = num_physical + 1; state_idx <= max_state; ++state_idx) {
        auto &state_ranges = per_state[state_idx];
        if (state_ranges.empty())
            continue;
        sort_and_merge_layer_ranges(state_ranges);
        mixed_ranges.insert(mixed_ranges.end(), state_ranges.begin(), state_ranges.end());
    }

    sort_and_merge_layer_ranges(mixed_ranges);
    return mixed_ranges;
}

static std::vector<MixedStateZRanges> collect_mixed_painted_z_ranges_by_state(const PrintObject &print_object, coordf_t object_height)
{
    std::vector<MixedStateZRanges> out;
    const Print *print = print_object.print();
    // Print modes (Single / Copy / Mirror) ignore the paint: no layer heights for it either.
    if (object_height <= EPSILON || print == nullptr || print->print_mode().forced())
        return out;

    const size_t num_physical = print->config().filament_colour.size();
    const size_t num_total    = print->mixed_filament_manager().total_filaments(num_physical);
    if (num_total <= num_physical)
        return out;

    const size_t max_state = std::min(num_total, size_t(EnforcerBlockerType::ExtruderMax));
    std::vector<std::vector<t_layer_height_range>> per_state(max_state + 1);
    const Transform3d object_to_print = print_object.trafo_centered();

    for (const ModelVolume *mv : print_object.model_object()->volumes) {
        if (mv == nullptr || !mv->is_model_part() || mv->mmu_segmentation_facets.empty())
            continue;

        const auto &used_states = mv->mmu_segmentation_facets.get_data().used_states;
        if (used_states.empty())
            continue;

        const Transform3d volume_to_print = object_to_print * mv->get_matrix();
        constexpr coordf_t thin_band = 0.01f;
        for (size_t state_idx = num_physical + 1; state_idx <= max_state; ++state_idx) {
            if (state_idx >= used_states.size() || !used_states[state_idx])
                continue;

            const auto facets = mv->mmu_segmentation_facets.get_facets_strict(*mv, static_cast<EnforcerBlockerType>(state_idx));
            if (facets.indices.empty() || facets.vertices.empty())
                continue;

            auto &state_ranges = per_state[state_idx];
            for (const auto &face : facets.indices) {
                double tri_z_min = DBL_MAX;
                double tri_z_max = -DBL_MAX;
                for (int i = 0; i < 3; ++i) {
                    const size_t vertex_idx = size_t(face[i]);
                    if (vertex_idx >= facets.vertices.size())
                        continue;
                    const Vec3d p = volume_to_print * facets.vertices[vertex_idx].cast<double>();
                    tri_z_min = std::min(tri_z_min, p.z());
                    tri_z_max = std::max(tri_z_max, p.z());
                }

                if (tri_z_min == DBL_MAX || tri_z_max == -DBL_MAX)
                    continue;

                coordf_t lo = std::max<coordf_t>(0.f, coordf_t(tri_z_min));
                coordf_t hi = std::min<coordf_t>(object_height, coordf_t(tri_z_max));
                if (hi <= lo + EPSILON) {
                    const coordf_t center = std::max<coordf_t>(0.f, std::min<coordf_t>(object_height, lo));
                    lo = std::max<coordf_t>(0.f, center - thin_band * 0.5f);
                    hi = std::min<coordf_t>(object_height, center + thin_band * 0.5f);
                }
                if (lo + EPSILON < hi)
                    state_ranges.emplace_back(lo, hi);
            }
        }
    }

    out.reserve(max_state > num_physical ? max_state - num_physical : 0);
    for (size_t state_idx = num_physical + 1; state_idx <= max_state; ++state_idx) {
        auto &state_ranges = per_state[state_idx];
        if (state_ranges.empty())
            continue;
        sort_and_merge_layer_ranges(state_ranges);
        if (!state_ranges.empty())
            out.push_back({ state_idx, std::move(state_ranges) });
    }
    return out;
}

static std::vector<LayerHeightRangeOverride> base_layer_height_overrides(const t_layer_config_ranges &ranges, coordf_t object_height)
{
    std::vector<LayerHeightRangeOverride> out;
    out.reserve(ranges.size());

    coordf_t last_hi = 0.f;
    for (const auto &[range, config] : ranges) {
        coordf_t lo = std::max(range.first, last_hi);
        coordf_t hi = std::min(range.second, object_height);
        if (lo + EPSILON >= hi)
            continue;

        const ConfigOption *layer_height_opt = config.option("layer_height");
        if (layer_height_opt == nullptr)
            continue;

        out.push_back({ lo, hi, coordf_t(layer_height_opt->getFloat()) });
        last_hi = hi;
    }
    return out;
}

static bool contains_z(const std::vector<t_layer_height_range> &ranges, coordf_t z)
{
    for (const t_layer_height_range &range : ranges) {
        if (z + EPSILON < range.first)
            break;
        if (z + EPSILON >= range.first && z < range.second - EPSILON)
            return true;
    }
    return false;
}

static bool get_override_height(const std::vector<LayerHeightRangeOverride> &ranges, coordf_t z, coordf_t &height_out)
{
    for (const LayerHeightRangeOverride &range : ranges) {
        if (z + EPSILON < range.lo)
            break;
        if (z + EPSILON >= range.lo && z < range.hi - EPSILON) {
            height_out = range.height;
            return true;
        }
    }
    return false;
}

static t_layer_config_ranges layer_ranges_with_dithering(const t_layer_config_ranges &base_ranges_map,
                                                         coordf_t                     object_height,
                                                         coordf_t                     default_layer_height,
                                                         const std::vector<t_layer_height_range> &mixed_ranges,
                                                         coordf_t                     dithering_step)
{
    if (object_height <= EPSILON || mixed_ranges.empty() || dithering_step <= EPSILON)
        return base_ranges_map;

    const std::vector<LayerHeightRangeOverride> base_ranges = base_layer_height_overrides(base_ranges_map, object_height);

    std::vector<coordf_t> boundaries;
    boundaries.reserve(2 + base_ranges.size() * 2 + mixed_ranges.size() * 2);
    boundaries.emplace_back(0.f);
    boundaries.emplace_back(object_height);
    for (const LayerHeightRangeOverride &range : base_ranges) {
        boundaries.emplace_back(range.lo);
        boundaries.emplace_back(range.hi);
    }
    for (const t_layer_height_range &range : mixed_ranges) {
        boundaries.emplace_back(range.first);
        boundaries.emplace_back(range.second);
    }

    std::sort(boundaries.begin(), boundaries.end());
    boundaries.erase(std::unique(boundaries.begin(), boundaries.end(), [](coordf_t a, coordf_t b) {
                        return std::abs(a - b) <= EPSILON;
                    }),
                     boundaries.end());

    std::vector<LayerHeightRangeOverride> merged_ranges;
    merged_ranges.reserve(boundaries.size());
    for (size_t i = 1; i < boundaries.size(); ++i) {
        const coordf_t lo = boundaries[i - 1];
        const coordf_t hi = boundaries[i];
        if (hi <= lo + EPSILON)
            continue;

        const coordf_t z_mid = 0.5f * (lo + hi);

        coordf_t target_height = default_layer_height;
        coordf_t base_height   = 0.f;
        if (contains_z(mixed_ranges, z_mid)) {
            target_height = dithering_step;
        } else if (get_override_height(base_ranges, z_mid, base_height)) {
            target_height = base_height;
        }

        if (std::abs(target_height - default_layer_height) <= EPSILON)
            continue;

        if (!merged_ranges.empty() &&
            std::abs(merged_ranges.back().height - target_height) <= EPSILON &&
            std::abs(merged_ranges.back().hi - lo) <= EPSILON) {
            merged_ranges.back().hi = hi;
        } else {
            merged_ranges.push_back({ lo, hi, target_height });
        }
    }

    t_layer_config_ranges out;
    for (const LayerHeightRangeOverride &range : merged_ranges) {
        if (range.hi <= range.lo + EPSILON)
            continue;
        ModelConfig cfg;
        cfg.set_key_value("layer_height", new ConfigOptionFloat(range.height));
        out.emplace(t_layer_height_range(range.lo, range.hi), std::move(cfg));
    }
    return out;
}

static bool mixed_state_heights(const MixedFilamentManager &mixed_mgr,
                                size_t                     num_physical,
                                size_t                     state_id,
                                coordf_t                   lower_bound,
                                coordf_t                   upper_bound,
                                coordf_t                  &height_a,
                                coordf_t                  &height_b)
{
    if (state_id <= num_physical)
        return false;

    const size_t idx = state_id - num_physical - 1;
    const auto  &mixed = mixed_mgr.mixed_filaments();
    if (idx >= mixed.size())
        return false;

    const int mix_b = std::clamp(mixed[idx].mix_b_percent, 0, 100);
    const coordf_t pct_b = coordf_t(mix_b) / coordf_t(100.f);
    const coordf_t pct_a = coordf_t(1.f) - pct_b;
    const coordf_t lo = std::max<coordf_t>(0.01f, lower_bound);
    const coordf_t hi = std::max<coordf_t>(lo, upper_bound);

    height_a = std::max<coordf_t>(0.01f, lo + pct_a * (hi - lo));
    height_b = std::max<coordf_t>(0.01f, lo + pct_b * (hi - lo));
    return true;
}

static coordf_t mixed_state_height_at_z(const MixedStateCadence &state, coordf_t z)
{
    const coordf_t cycle = std::max<coordf_t>(0.01f, state.height_a + state.height_b);
    coordf_t phase = std::fmod(std::max<coordf_t>(0.f, z), cycle);
    if (phase < 0.f)
        phase += cycle;
    return (phase < state.height_a) ? state.height_a : state.height_b;
}

static void append_state_cadence_boundaries(std::vector<coordf_t> &boundaries,
                                            const t_layer_height_range &range,
                                            coordf_t                   height_a,
                                            coordf_t                   height_b)
{
    const coordf_t cycle = height_a + height_b;
    if (cycle <= EPSILON || range.second <= range.first + EPSILON)
        return;

    const int k_start = int(std::floor(range.first / cycle)) - 1;
    coordf_t boundary = coordf_t(k_start) * cycle;
    size_t guard = 0;
    while (boundary <= range.second + cycle + EPSILON && guard++ < 200000) {
        if (boundary > range.first + EPSILON && boundary < range.second - EPSILON)
            boundaries.emplace_back(boundary);
        const coordf_t split = boundary + height_a;
        if (split > range.first + EPSILON && split < range.second - EPSILON)
            boundaries.emplace_back(split);
        boundary += cycle;
    }
}

static t_layer_config_ranges layer_ranges_with_height_weighted_mixed(
    const t_layer_config_ranges &base_ranges_map,
    coordf_t                     object_height,
    coordf_t                     default_layer_height,
    const std::vector<MixedStateZRanges> &mixed_state_ranges,
    const MixedFilamentManager  &mixed_mgr,
    size_t                       num_physical,
    coordf_t                     lower_bound,
    coordf_t                     upper_bound)
{
    if (object_height <= EPSILON || mixed_state_ranges.empty())
        return base_ranges_map;

    const std::vector<LayerHeightRangeOverride> base_ranges = base_layer_height_overrides(base_ranges_map, object_height);

    std::vector<MixedStateCadence> states;
    states.reserve(mixed_state_ranges.size());
    for (const MixedStateZRanges &state_ranges : mixed_state_ranges) {
        coordf_t height_a = 0.f;
        coordf_t height_b = 0.f;
        if (!mixed_state_heights(mixed_mgr, num_physical, state_ranges.state_id, lower_bound, upper_bound, height_a, height_b))
            continue;
        states.push_back({ state_ranges.state_id, height_a, height_b, state_ranges.ranges });
    }
    if (states.empty())
        return base_ranges_map;

    std::vector<coordf_t> boundaries;
    boundaries.reserve(2 + base_ranges.size() * 2 + states.size() * 64);
    boundaries.emplace_back(0.f);
    boundaries.emplace_back(object_height);
    for (const LayerHeightRangeOverride &range : base_ranges) {
        boundaries.emplace_back(range.lo);
        boundaries.emplace_back(range.hi);
    }
    for (const MixedStateCadence &state : states) {
        for (const t_layer_height_range &range : state.ranges) {
            boundaries.emplace_back(range.first);
            boundaries.emplace_back(range.second);
            append_state_cadence_boundaries(boundaries, range, state.height_a, state.height_b);
        }
    }

    std::sort(boundaries.begin(), boundaries.end());
    boundaries.erase(std::unique(boundaries.begin(), boundaries.end(), [](coordf_t a, coordf_t b) {
                        return std::abs(a - b) <= EPSILON;
                    }),
                     boundaries.end());

    std::vector<LayerHeightRangeOverride> merged_ranges;
    merged_ranges.reserve(boundaries.size());
    for (size_t i = 1; i < boundaries.size(); ++i) {
        const coordf_t lo = boundaries[i - 1];
        const coordf_t hi = boundaries[i];
        if (hi <= lo + EPSILON)
            continue;

        const coordf_t z_mid = 0.5f * (lo + hi);
        coordf_t target_height = default_layer_height;
        coordf_t base_height   = 0.f;
        const bool has_base_override = get_override_height(base_ranges, z_mid, base_height);
        if (has_base_override)
            target_height = base_height;

        bool has_mixed = false;
        coordf_t mixed_height = target_height;
        for (const MixedStateCadence &state : states) {
            if (!contains_z(state.ranges, z_mid))
                continue;
            const coordf_t state_height = mixed_state_height_at_z(state, z_mid);
            if (!has_mixed) {
                mixed_height = state_height;
                has_mixed = true;
            } else {
                mixed_height = std::min(mixed_height, state_height);
            }
        }
        if (has_mixed)
            target_height = mixed_height;

        if (std::abs(target_height - default_layer_height) <= EPSILON)
            continue;

        if (!merged_ranges.empty() &&
            std::abs(merged_ranges.back().height - target_height) <= EPSILON &&
            std::abs(merged_ranges.back().hi - lo) <= EPSILON) {
            merged_ranges.back().hi = hi;
        } else {
            merged_ranges.push_back({ lo, hi, target_height });
        }
    }

    t_layer_config_ranges out;
    for (const LayerHeightRangeOverride &range : merged_ranges) {
        if (range.hi <= range.lo + EPSILON)
            continue;
        ModelConfig cfg;
        cfg.set_key_value("layer_height", new ConfigOptionFloat(range.height));
        out.emplace(t_layer_height_range(range.lo, range.hi), std::move(cfg));
    }
    return out;
}

} // namespace

bool PrintObject::update_layer_height_profile(const ModelObject          &model_object,
                                              const SlicingParameters    &slicing_parameters,
                                              std::vector<coordf_t>      &layer_height_profile,
                                              const PrintObject          *print_object)
{
    bool updated = false;

    const t_layer_config_ranges *ranges_to_use = &model_object.layer_config_ranges;
    t_layer_config_ranges        mixed_gradient_ranges;
    t_layer_config_ranges        dithering_ranges;
    if (print_object != nullptr && print_object->print() != nullptr) {
        const DynamicPrintConfig &full_cfg = print_object->print()->full_print_config();
        const PrintConfig        &print_cfg = print_object->print()->config();

        bool height_weighted_mode = print_cfg.mixed_filament_gradient_mode.value;
        if (full_cfg.has("mixed_filament_gradient_mode")) {
            if (const ConfigOptionBool *opt = full_cfg.option<ConfigOptionBool>("mixed_filament_gradient_mode"))
                height_weighted_mode = opt->value;
            else if (const ConfigOptionInt *opt = full_cfg.option<ConfigOptionInt>("mixed_filament_gradient_mode"))
                height_weighted_mode = (opt->value != 0);
        }

        coordf_t mixed_lower = coordf_t(print_cfg.mixed_filament_height_lower_bound.value);
        coordf_t mixed_upper = coordf_t(print_cfg.mixed_filament_height_upper_bound.value);
        if (full_cfg.has("mixed_filament_height_lower_bound"))
            mixed_lower = coordf_t(full_cfg.opt_float("mixed_filament_height_lower_bound"));
        if (full_cfg.has("mixed_filament_height_upper_bound"))
            mixed_upper = coordf_t(full_cfg.opt_float("mixed_filament_height_upper_bound"));
        mixed_lower = std::max<coordf_t>(0.01f, mixed_lower);
        mixed_upper = std::max<coordf_t>(mixed_lower, mixed_upper);

        if (height_weighted_mode) {
            const coordf_t object_height = slicing_parameters.object_print_z_uncompensated_height();
            const auto mixed_states = collect_mixed_painted_z_ranges_by_state(*print_object, object_height);
            if (!mixed_states.empty()) {
                mixed_gradient_ranges = layer_ranges_with_height_weighted_mixed(*ranges_to_use,
                                                                                object_height,
                                                                                slicing_parameters.layer_height,
                                                                                mixed_states,
                                                                                print_object->print()->mixed_filament_manager(),
                                                                                print_cfg.filament_colour.size(),
                                                                                mixed_lower,
                                                                                mixed_upper);
                ranges_to_use = &mixed_gradient_ranges;
            }
        }

        coordf_t                  dithering_step = coordf_t(print_object->print()->config().dithering_z_step_size.value);
        bool                      local_z_mode = print_object->print()->config().dithering_local_z_mode.value;
        bool                      painted_zones_only = print_object->print()->config().dithering_step_painted_zones_only.value;
        if (full_cfg.has("dithering_z_step_size"))
            dithering_step = coordf_t(full_cfg.opt_float("dithering_z_step_size"));
        if (full_cfg.has("dithering_local_z_mode")) {
            if (const ConfigOptionBool *opt = full_cfg.option<ConfigOptionBool>("dithering_local_z_mode"))
                local_z_mode = opt->value;
            else if (const ConfigOptionInt *opt = full_cfg.option<ConfigOptionInt>("dithering_local_z_mode"))
                local_z_mode = (opt->value != 0);
        }
        if (full_cfg.has("dithering_step_painted_zones_only"))
            painted_zones_only = full_cfg.opt_bool("dithering_step_painted_zones_only");

        if (!height_weighted_mode && !local_z_mode && dithering_step > EPSILON) {
            const coordf_t object_height = slicing_parameters.object_print_z_uncompensated_height();
            std::vector<t_layer_height_range> mixed_ranges;
            if (painted_zones_only)
                mixed_ranges = collect_mixed_painted_z_ranges(*print_object, object_height);
            else if (object_height > EPSILON)
                mixed_ranges.emplace_back(0.f, object_height);

            if (!mixed_ranges.empty()) {
                dithering_ranges = layer_ranges_with_dithering(*ranges_to_use,
                                                               object_height,
                                                               slicing_parameters.layer_height,
                                                               mixed_ranges,
                                                               dithering_step);
                ranges_to_use = &dithering_ranges;
            }
        }
    }
    const bool has_dithering_ranges = (ranges_to_use != &model_object.layer_config_ranges);

    if (layer_height_profile.empty()) {
        // use the constructor because the assignement is crashing on ASAN OsX
        layer_height_profile = std::vector<coordf_t>(model_object.layer_height_profile.get());
//        layer_height_profile = model_object.layer_height_profile;
        // The layer height returned is sampled with high density for the UI layer height painting
        // and smoothing tool to work.
        updated = true;
    }

    // Verify the layer_height_profile.
    if (!layer_height_profile.empty() &&
        // Must not be of even length.
        ((layer_height_profile.size() & 1) != 0 ||
            // Last entry must be at the top of the object.
            std::abs(layer_height_profile[layer_height_profile.size() - 2] - slicing_parameters.object_print_z_uncompensated_max + slicing_parameters.object_print_z_min) > 1e-3))
        layer_height_profile.clear();

    // Snapmaker #757: a differing first layer height must NOT force regeneration: doing so discards a
    // valid variable layer height profile (e.g. loaded from a 3MF) and replaces it with a fixed-height
    // profile. generate_object_layers() applies the first layer height itself whenever it is fixed
    // (no raft, or a bridging first object layer over a raft), so the profile's first segment does not
    // need to match it here. Edge: the dithering / mixed-height ranges still regenerate the profile.
    if (layer_height_profile.empty() || has_dithering_ranges) {
        //layer_height_profile = layer_height_profile_adaptive(slicing_parameters, model_object.layer_config_ranges, model_object.volumes);
        layer_height_profile = layer_height_profile_from_ranges(slicing_parameters, *ranges_to_use);
        // The layer height profile is already compressed.
        updated = true;
    }

    return updated;
}
//BBS:
void PrintObject::get_certain_layers(float start, float end, std::vector<LayerPtrs> &out, std::vector<BoundingBox> &boundingbox_objects)
{
    BoundingBox temp;
    LayerPtrs   out_temp;
    for (const auto &layer : layers()) {
        if (layer->print_z < start) continue;

        if (layer->print_z > end + EPSILON) break;
        temp.merge(layer->loverhangs_bbox);
        out_temp.emplace_back(layer);
    }
    boundingbox_objects.emplace_back(std::move(temp));
    out.emplace_back(std::move(out_temp));
};

Points PrintObject::get_instances_shift_without_plate_offset()
{
    Points out;
    out.reserve(m_instances.size());
    for (const auto& instance : m_instances)
        out.push_back(instance.shift_without_plate_offset());

    return out;
}

// Only active if config->infill_only_where_needed. This step trims the sparse infill,
// so it acts as an internal support. It maintains all other infill types intact.
// Here the internal surfaces and perimeters have to be supported by the sparse infill.
//FIXME The surfaces are supported by a sparse infill, but the sparse infill is only as large as the area to support.
// Likely the sparse infill will not be anchored correctly, so it will not work as intended.
// Also one wishes the perimeters to be supported by a full infill.
// Idempotence of this method is guaranteed by the fact that we don't remove things from
// fill_surfaces but we only turn them into VOID surfaces, thus preserving the boundaries.
void PrintObject::clip_fill_surfaces()
{
    if (! PrintObject::infill_only_where_needed)
        return;
    bool has_infill = false;
    for (size_t i = 0; i < this->num_printing_regions(); ++ i)
        if (this->printing_region(i).config().sparse_infill_density > 0) {
            has_infill = true;
            break;
        }
    if (! has_infill)
        return;

    // We only want infill under ceilings; this is almost like an
    // internal support material.
    // Proceed top-down, skipping the bottom layer.
    Polygons upper_internal;
    for (int layer_id = int(m_layers.size()) - 1; layer_id > 0; -- layer_id) {
        Layer *layer       = m_layers[layer_id];
        Layer *lower_layer = m_layers[layer_id - 1];
        // Detect things that we need to support.
        // Cummulative fill surfaces.
        Polygons fill_surfaces;
        // Solid surfaces to be supported.
        Polygons overhangs;
        for (const LayerRegion *layerm : layer->m_regions)
            for (const Surface &surface : layerm->fill_surfaces.surfaces) {
                Polygons polygons = to_polygons(surface.expolygon);
                if (surface.is_solid())
                    polygons_append(overhangs, polygons);
                polygons_append(fill_surfaces, std::move(polygons));
            }
        Polygons lower_layer_fill_surfaces;
        Polygons lower_layer_internal_surfaces;
        for (const LayerRegion *layerm : lower_layer->m_regions)
            for (const Surface &surface : layerm->fill_surfaces.surfaces) {
                Polygons polygons = to_polygons(surface.expolygon);
                if (surface.surface_type == stInternal || surface.surface_type == stInternalVoid)
                    polygons_append(lower_layer_internal_surfaces, polygons);
                polygons_append(lower_layer_fill_surfaces, std::move(polygons));
            }
        // We also need to support perimeters when there's at least one full unsupported loop
        {
            // Get perimeters area as the difference between slices and fill_surfaces
            // Only consider the area that is not supported by lower perimeters
            Polygons perimeters = intersection(diff(layer->lslices, fill_surfaces), lower_layer_fill_surfaces);
            // Only consider perimeter areas that are at least one extrusion width thick.
            //FIXME Offset2 eats out from both sides, while the perimeters are create outside in.
            //Should the pw not be half of the current value?
            float pw = FLT_MAX;
            for (const LayerRegion *layerm : layer->m_regions)
                pw = std::min(pw, (float)layerm->flow(frPerimeter).scaled_width());
            // Append such thick perimeters to the areas that need support
            polygons_append(overhangs, opening(perimeters, pw));
        }
        // Merge the new overhangs, find new internal infill.
        polygons_append(upper_internal, std::move(overhangs));
        const auto closing_radius = scaled<float>(2.f);
        upper_internal = intersection(
            // Regularize the overhang regions, so that the infill areas will not become excessively jagged.
            smooth_outward(
                closing(upper_internal, closing_radius, jtSquare, 0.),
                scaled<coord_t>(0.1)),
            lower_layer_internal_surfaces);
        // Apply new internal infill to regions.
        for (LayerRegion *layerm : lower_layer->m_regions) {
            if (layerm->region().config().sparse_infill_density.value == 0)
                continue;
            Polygons internal;
            for (Surface &surface : layerm->fill_surfaces.surfaces)
                if (surface.surface_type == stInternal || surface.surface_type == stInternalVoid)
                    polygons_append(internal, std::move(surface.expolygon));
            layerm->fill_surfaces.remove_types({ stInternal, stInternalVoid });
            layerm->fill_surfaces.append(intersection_ex(internal, upper_internal, ApplySafetyOffset::Yes), stInternal);
            layerm->fill_surfaces.append(diff_ex        (internal, upper_internal, ApplySafetyOffset::Yes), stInternalVoid);
            // If there are voids it means that our internal infill is not adjacent to
            // perimeters. In this case it would be nice to add a loop around infill to
            // make it more robust and nicer. TODO.
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
            layerm->export_region_fill_surfaces_to_svg_debug("6_clip_fill_surfaces");
#endif
        }
        m_print->throw_if_canceled();
    }
}

void PrintObject::prepare_under_top_infill()
{
    const int         depth   = m_config.under_top_infill_layers.value;
    const double      target  = m_config.under_top_infill_density.value;
    const bool        enabled = depth > 0 && target >= 1. && target <= 99. && !m_print->config().spiral_mode;
    const double      min_width = m_config.under_top_infill_min_width.value;
    UnderTopInfill    projection(depth, m_config.under_top_infill_scope.value == UnderTopInfillScope::TopmostOnly,
                                 min_width > 0. ? float(scale_(0.5 * min_width)) : 0.f);
    const ExPolygons* upper_slices = nullptr;

    for (auto it = m_layers.rbegin(); it != m_layers.rend(); ++it) {
        Layer& layer = **it;
        layer.under_top_infill_mask.clear(); // Also clear stale masks when the feature is switched off.
        if (!enabled)
            continue;

        m_print->throw_if_canceled();
        ExPolygons tops, solid, sparse, already_dense;
        bool       has_fill = false;
        double     line_spacing = 0.; // widest sparse line spacing of the eligible regions, mm
        for (const LayerRegion* region : layer.regions()) {
            const PrintRegionConfig& rc = region->region().config();
            const bool eligible = rc.sparse_infill_density.value > 0. && region->adaptive_merge_patches.empty() &&
                                  supports_under_top_infill(rc.sparse_infill_pattern.value, rc.adaptive_infill_mode.value);
            has_fill |= !region->fill_surfaces.empty();
            if (eligible && projection.active())
                line_spacing = std::max(line_spacing, double(region->flow(frInfill).spacing()));
            for (const Surface& surface : region->fill_surfaces.surfaces) {
                if (surface.is_top() && rc.top_shell_layers.value > 0 && rc.top_surface_density.value > 0.)
                    tops.push_back(surface.expolygon);
                else if (projection.active()) {
                    if (surface.surface_type == stInternalSolid)
                        solid.push_back(surface.expolygon);
                    else if (surface.surface_type == stInternal && eligible) {
                        sparse.push_back(surface.expolygon);
                        if (rc.sparse_infill_density.value >= target)
                            already_dense.push_back(surface.expolygon);
                    }
                }
            }
        }
        ExPolygons mask = projection.step(std::move(tops), std::move(solid), sparse, upper_slices);
        if (!mask.empty()) {
            // Merge fragments: on slopes and around steps the band arrives as slivers that a gap narrower than one
            // line of the target density separates. Close such gaps (radius = half the target line spacing, so a gap
            // up to one target line spacing wide is bridged: too narrow to hold a line of its own at that density),
            // then clip back to the eligible sparse area, so density never appears where there was no sparse infill.
            // Only the output is closed; the bands themselves keep their exact footprints.
            if (line_spacing > 0.)
                mask = intersection_ex(closing_ex(mask, float(scale_(0.5 * line_spacing * 100. / target))), sparse);
            // A denser height modifier consumes one layer of the band without changing its own paths.
            if (!already_dense.empty() && !mask.empty())
                mask = diff_ex(mask, already_dense);
        }
        layer.under_top_infill_mask = std::move(mask);
        // A layer of walls only does not count as a cover.
        upper_slices = has_fill ? &layer.lslices : nullptr;
    }
}

void PrintObject::discover_horizontal_shells()
{
    BOOST_LOG_TRIVIAL(trace) << "discover_horizontal_shells()";

    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
        for (size_t i = 0; i < m_layers.size(); ++ i) {
            m_print->throw_if_canceled();
            Layer 					*layer  = m_layers[i];
            LayerRegion             *layerm = layer->regions()[region_id];
            const PrintRegionConfig &region_config = layerm->region().config();

            if (!region_config.extra_solid_infills.value.empty() &&
                check_layer_id_pattern(region_config.extra_solid_infills.value, i)) {
                // Insert a solid internal layer. Mark stInternal surfaces as stInternalSolid.
                for (Surface& surface : layerm->fill_surfaces.surfaces)
                    if (surface.surface_type == stInternal)
                        surface.surface_type = stInternalSolid;
            }

            // If ensure_vertical_shell_thickness, then the rest has already been performed by discover_vertical_shells().
            if (region_config.ensure_vertical_shell_thickness.value == evstAll)
                continue;

            coordf_t print_z  = layer->print_z;
            coordf_t bottom_z = layer->bottom_z();
            // Ultra (over-support surfaces): a 4th type to propagate downwards, and only when the
            // feature is on - so with the switch off this loop runs exactly the three iterations
            // it always ran.
            const size_t num_surface_types = region_config.over_support_surfaces.value ? 4 : 3;
            for (size_t idx_surface_type = 0; idx_surface_type < num_surface_types; ++ idx_surface_type) {
                m_print->throw_if_canceled();
                SurfaceType type = (idx_surface_type == 0) ? stTop : (idx_surface_type == 1) ? stBottom :
                                   (idx_surface_type == 2) ? stBottomBridge : stBottomOverSupport;
                int num_solid_layers = (type == stTop) ? region_config.top_shell_layers.value : region_config.bottom_shell_layers.value;
                if (num_solid_layers == 0)
                	continue;
                // Find slices of current type for current layer.
                // Use slices instead of fill_surfaces, because they also include the perimeter area,
                // which needs to be propagated in shells; we need to grow slices like we did for
                // fill_surfaces though. Using both ungrown slices and grown fill_surfaces will
                // not work in some situations, as there won't be any grown region in the perimeter
                // area (this was seen in a model where the top layer had one extra perimeter, thus
                // its fill_surfaces were thinner than the lower layer's infill), however it's the best
                // solution so far. Growing the external slices by EXTERNAL_INFILL_MARGIN will put
                // too much solid infill inside nearly-vertical slopes.

                // Surfaces including the area of perimeters. Everything, that is visible from the top / bottom
                // (not covered by a layer above / below).
                // This does not contain the areas covered by perimeters!
                Polygons solid;
                for (const Surface &surface : layerm->slices.surfaces)
                    if (surface.surface_type == type)
                        polygons_append(solid, to_polygons(surface.expolygon));
                // Infill areas (slices without the perimeters).
                for (const Surface &surface : layerm->fill_surfaces.surfaces)
                    if (surface.surface_type == type)
                        polygons_append(solid, to_polygons(surface.expolygon));
                if (solid.empty())
                    continue;
//                Slic3r::debugf "Layer %d has %s surfaces\n", $i, ($type == stTop) ? 'top' : 'bottom';

                // Scatter top / bottom regions to other layers. Scattering process is inherently serial, it is difficult to parallelize without locking.
                for (int n = (type == stTop) ? int(i) - 1 : int(i) + 1;
                	(type == stTop) ?
                		(n >= 0                   && (int(i) - n < num_solid_layers ||
                								 	  print_z - m_layers[n]->print_z < region_config.top_shell_thickness.value - EPSILON)) :
                		(n < int(m_layers.size()) && (n - int(i) < num_solid_layers ||
                									  m_layers[n]->bottom_z() - bottom_z < region_config.bottom_shell_thickness.value - EPSILON));
                	(type == stTop) ? -- n : ++ n)
                {
//                    Slic3r::debugf "  looking for neighbors on layer %d...\n", $n;
                    // Reference to the lower layer of a TOP surface, or an upper layer of a BOTTOM surface.
                    LayerRegion *neighbor_layerm = m_layers[n]->regions()[region_id];

                    // find intersection between neighbor and current layer's surfaces
                    // intersections have contours and holes
                    // we update $solid so that we limit the next neighbor layer to the areas that were
                    // found on this one - in other words, solid shells on one layer (for a given external surface)
                    // are always a subset of the shells found on the previous shell layer
                    // this approach allows for DWIM in hollow sloping vases, where we want bottom
                    // shells to be generated in the base but not in the walls (where there are many
                    // narrow bottom surfaces): reassigning $solid will consider the 'shadow' of the
                    // upper perimeter as an obstacle and shell will not be propagated to more upper layers
                    //FIXME How does it work for stInternalBRIDGE? This is set for sparse infill. Likely this does not work.
                    Polygons new_internal_solid;
                    {
                        Polygons internal;
                        for (const Surface &surface : neighbor_layerm->fill_surfaces.surfaces)
                            if (surface.surface_type == stInternal || surface.surface_type == stInternalSolid)
                                polygons_append(internal, to_polygons(surface.expolygon));
                        new_internal_solid = intersection(solid, internal, ApplySafetyOffset::Yes);
                    }
                    if (new_internal_solid.empty()) {
                        // No internal solid needed on this layer. In order to decide whether to continue
                        // searching on the next neighbor (thus enforcing the configured number of solid
                        // layers, use different strategies according to configured infill density:
                        
                        // Orca: Also use the same strategy if the user has selected to further reduce
                        // the amount of solid infill on walls.
                        if (region_config.sparse_infill_density.value == 0 || region_config.ensure_vertical_shell_thickness.value == evstCriticalOnly || region_config.ensure_vertical_shell_thickness.value == evstNone) {
                            // If user expects the object to be void (for example a hollow sloping vase),
                            // don't continue the search. In this case, we only generate the external solid
                            // shell if the object would otherwise show a hole (gap between perimeters of
                            // the two layers), and internal solid shells are a subset of the shells found
                            // on each previous layer.
                            goto EXTERNAL;
                        } else {
                            // If we have internal infill, we can generate internal solid shells freely.
                            continue;
                        }
                    }

                    float factor = 0.0f;
                    if (region_config.sparse_infill_density.value == 0)
                        factor = 1.0f;
                    else if (region_config.ensure_vertical_shell_thickness.value == evstNone)
                        factor = 0.5f;
                    else if (region_config.ensure_vertical_shell_thickness.value == evstCriticalOnly)
                        factor = 0.2f;
                    if (factor > 0.0f) {
                        // if we're printing a hollow object we discard any solid shell thinner
                        // than a perimeter width, since it's probably just crossing a sloping wall
                        // and it's not wanted in a hollow print even if it would make sense when
                        // obeying the solid shell count option strictly (DWIM!)

                        // Orca: Also use the same strategy if the user has selected to reduce
                        // the amount of solid infill on walls. However reduce the margin to 20% overhang
                        // as we want to generate infill on sloped vertical surfaces but still keep a small amount of
                        // filtering. This is an arbitrary value to make this option safe
                        // by ensuring that top surfaces, especially slanted ones dont go **completely** unsupported
                        // especially when using single perimeter top layers.
                        float    margin     = float(neighbor_layerm->flow(frExternalPerimeter).scaled_width()) * factor;
                        Polygons too_narrow = diff(new_internal_solid,
                                                   opening(new_internal_solid, margin, margin + ClipperSafetyOffset, jtMiter, 5));
                        // Trim the regularized region by the original region.
                        if (!too_narrow.empty())
                            new_internal_solid = solid = diff(new_internal_solid, too_narrow);
                    }

                    // make sure the new internal solid is wide enough, as it might get collapsed
                    // when spacing is added in Fill.pm
                    {
                        //FIXME Vojtech: Disable this and you will be sorry.
                        float margin = (region_config.ensure_vertical_shell_thickness.value != evstNone ? 3.f : 1.0f) * layerm->flow(frSolidInfill).scaled_width(); // require at least this size
                        // we use a higher miterLimit here to handle areas with acute angles
                        // in those cases, the default miterLimit would cut the corner and we'd
                        // get a triangle in $too_narrow; if we grow it below then the shell
                        // would have a different shape from the external surface and we'd still
                        // have the same angle, so the next shell would be grown even more and so on.
                        Polygons too_narrow = diff(
                            new_internal_solid,
                            opening(new_internal_solid, margin, margin + ClipperSafetyOffset, jtMiter, 5));
                        if (! too_narrow.empty()) {
                            // grow the collapsing parts and add the extra area to  the neighbor layer
                            // as well as to our original surfaces so that we support this
                            // additional area in the next shell too
                            // make sure our grown surfaces don't exceed the fill area
                            Polygons internal;
                            for (const Surface &surface : neighbor_layerm->fill_surfaces.surfaces)
                                if (surface.is_internal() && !surface.is_bridge())
                                    polygons_append(internal, to_polygons(surface.expolygon));
                            polygons_append(new_internal_solid,
                                intersection(
                                    expand(too_narrow, +margin),
                                    // Discard bridges as they are grown for anchoring and we can't
                                    // remove such anchors. (This may happen when a bridge is being
                                    // anchored onto a wall where little space remains after the bridge
                                    // is grown, and that little space is an internal solid shell so
                                    // it triggers this too_narrow logic.)
                                    internal));
                            // solid = new_internal_solid;
                        }
                    }

                    // internal-solid are the union of the existing internal-solid surfaces
                    // and new ones
                    SurfaceCollection backup = std::move(neighbor_layerm->fill_surfaces);
                    polygons_append(new_internal_solid, to_polygons(backup.filter_by_type(stInternalSolid)));
                    ExPolygons internal_solid = union_ex(new_internal_solid);
                    // assign new internal-solid surfaces to layer
                    neighbor_layerm->fill_surfaces.set(internal_solid, stInternalSolid);
                    // subtract intersections from layer surfaces to get resulting internal surfaces
                    Polygons polygons_internal = to_polygons(std::move(internal_solid));
                    ExPolygons internal = diff_ex(backup.filter_by_type(stInternal), polygons_internal, ApplySafetyOffset::Yes);
                    // assign resulting internal surfaces to layer
                    neighbor_layerm->fill_surfaces.append(internal, stInternal);
                    polygons_append(polygons_internal, to_polygons(std::move(internal)));
                    // assign top and bottom surfaces to layer
                    backup.keep_types({ stTop, stBottom, stBottomBridge, stBottomOverSupport });
                    std::vector<SurfacesPtr> top_bottom_groups;
                    backup.group(&top_bottom_groups);
                    for (SurfacesPtr &group : top_bottom_groups)
                        neighbor_layerm->fill_surfaces.append(
                            diff_ex(group, polygons_internal),
                            // Use an existing surface as a template, it carries the bridge angle etc.
                            *group.front());
                }
		EXTERNAL:;
            } // foreach type (stTop, stBottom, stBottomBridge)
        } // for each layer
    }     // for each region

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        for (const Layer *layer : m_layers) {
            const LayerRegion *layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("5_discover_horizontal_shells");
            layerm->export_region_fill_surfaces_to_svg_debug("5_discover_horizontal_shells");
        } // for each layer
    }     // for each region
#endif    /* SLIC3R_DEBUG_SLICE_PROCESSING */
} // void PrintObject::discover_horizontal_shells()

// combine fill surfaces across layers to honor the "infill every N layers" option
// Idempotence of this method is guaranteed by the fact that we don't remove things from
// fill_surfaces but we only turn them into VOID surfaces, thus preserving the boundaries.
void PrintObject::combine_infill()
{
    // Work on each region separately.
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++ region_id) {
        const PrintRegion &region = this->printing_region(region_id);
        //BBS
        const bool enable_combine_infill = region.config().infill_combination.value;
        if (enable_combine_infill == false || region.config().sparse_infill_density == 0.)
            continue;
        // A region merged into mixed-nozzle slabs already prints its fill once per slab
        // (combine_adaptive_infill()); combining it again would stack two thickness plans.
        if (std::any_of(m_layers.begin(), m_layers.end(), [region_id](const Layer *layer) {
                return ! layer->get_region(int(region_id))->adaptive_merge_patches.empty();
            }))
            continue;

        // Support internal solid infill when sparse_infill_density is 100%
        const bool          use_solid_infill = fabs(region.config().sparse_infill_density.value - 100.) < EPSILON;
        const SurfaceType   surface_type     = use_solid_infill ? stInternalSolid : stInternal;
        const InfillPattern infill_pattern   = use_solid_infill ? region.config().internal_solid_infill_pattern :
                                                                  region.config().sparse_infill_pattern;

        // Limit the number of combined layers to the maximum height allowed by this regions' nozzle.
        //FIXME limit the layer height to max_layer_height
        double nozzle_diameter = nozzle_diameter_for_filament(this->print()->config(), unsigned(region.config().wall_filament.value));
        nozzle_diameter = std::min(nozzle_diameter, nozzle_diameter_for_filament(this->print()->config(), unsigned(region.config().sparse_infill_filament.value)));
        nozzle_diameter = std::min(nozzle_diameter, nozzle_diameter_for_filament(this->print()->config(), unsigned(region.config().solid_infill_filament.value)));
        
        //Orca: Limit combination of infill to up to infill_combination_max_layer_height
        const double infill_combination_max_layer_height = region.config().infill_combination_max_layer_height.get_abs_value(nozzle_diameter);
        nozzle_diameter = infill_combination_max_layer_height > 0 ? std::min(infill_combination_max_layer_height, nozzle_diameter) : nozzle_diameter;
        
        // define the combinations
        std::vector<size_t> combine(m_layers.size(), 0);
        {
            double current_height = 0.;
            size_t num_layers = 0;
            for (size_t layer_idx = 0; layer_idx < m_layers.size(); ++ layer_idx) {
                m_print->throw_if_canceled();
                const Layer *layer = m_layers[layer_idx];
                if (layer->id() == 0)
                    // Skip first print layer (which may not be first layer in array because of raft).
                    continue;
                // Check whether the combination of this layer with the lower layers' buffer
                // would exceed max layer height or max combined layer count.
                // BBS: automatically calculate how many layers should be combined
                if (current_height + layer->height >= nozzle_diameter + EPSILON) {
                    // Append combination to lower layer (none for the first object layer above a raft).
                    if (layer_idx > 0)
                        combine[layer_idx - 1] = num_layers;
                    current_height = 0.;
                    num_layers = 0;
                }
                current_height += layer->height;
                ++ num_layers;
            }

            // Append lower layers (if any) to uppermost layer.
            combine[m_layers.size() - 1] = num_layers;
        }

        // loop through layers to which we have assigned layers to combine
        for (size_t layer_idx = 0; layer_idx < m_layers.size(); ++ layer_idx) {
            m_print->throw_if_canceled();
            size_t num_layers = combine[layer_idx];
			if (num_layers <= 1)
                continue;
            // Get all the LayerRegion objects to be combined.
            std::vector<LayerRegion*> layerms;
            layerms.reserve(num_layers);
			for (size_t i = layer_idx + 1 - num_layers; i <= layer_idx; ++ i)
                layerms.emplace_back(m_layers[i]->regions()[region_id]);
            // We need to perform a multi-layer intersection, so let's split it in pairs.
            // Initialize the intersection with the candidates of the lowest layer.
            ExPolygons intersection = to_expolygons(layerms.front()->fill_surfaces.filter_by_type(surface_type));
            // Start looping from the second layer and intersect the current intersection with it.
            for (size_t i = 1; i < layerms.size(); ++ i)
                intersection = intersection_ex(layerms[i]->fill_surfaces.filter_by_type(surface_type), intersection);
            if (intersection.empty())
                continue;
//            Slic3r::debugf "  combining %d %s regions from layers %d-%d\n",
//                scalar(@$intersection),
//                ($type == stInternal ? 'internal' : 'internal-solid'),
//                $layer_idx-($every-1), $layer_idx;
            // intersection now contains the regions that can be combined across the full amount of layers,
            // so let's remove those areas from all layers.
            Polygons intersection_with_clearance;
            intersection_with_clearance.reserve(intersection.size());
            float clearance_offset =
                0.5f * layerms.back()->flow(frPerimeter).scaled_width() +
             // Because fill areas for rectilinear and honeycomb are grown
             // later to overlap perimeters, we need to counteract that too.
                ((infill_pattern == ipRectilinear   ||
                  infill_pattern == ipMonotonic     ||
                  infill_pattern == ipGrid          ||
                  infill_pattern == ipLateralLattice     ||
                  infill_pattern == ipLine          ||
                  infill_pattern == ipHoneycomb     ||
                  infill_pattern == ipLateralHoneycomb) ? 1.5f : 0.5f) *
                    layerms.back()->flow(frSolidInfill).scaled_width();
            // Keep each reinforced footprint at its own Z without disabling combination
            // elsewhere. Allow for the clearance subsequently removed on the lower layers.
            if (!use_solid_infill) {
                ExPolygons reinforced;
                for (const LayerRegion *layerm : layerms) {
                    const ExPolygons &mask = layerm->layer()->under_top_infill_mask;
                    if (!mask.empty())
                        append(reinforced, intersection_ex(intersection, mask));
                }
                if (!reinforced.empty())
                    intersection = diff_ex(intersection, offset(union_ex(reinforced), clearance_offset));
            }
            // The band behind light walls is printed at every layer, up to its edge: it needs no clearance.
            const bool light_wall_band = ! use_solid_infill && std::any_of(layerms.begin(), layerms.end(),
                [](const LayerRegion *layerm) { return ! layerm->light_wall_band.empty(); });
            if (light_wall_band)
                for (const LayerRegion *layerm : layerms)
                    intersection = diff_ex(intersection, layerm->light_wall_band);
            const double area_threshold = layerms.front()->infill_area_threshold();
            if (area_threshold > 0.)
                intersection.erase(std::remove_if(intersection.begin(), intersection.end(),
                    [area_threshold](const ExPolygon &expoly) { return expoly.area() <= area_threshold; }),
                    intersection.end());
            if (intersection.empty())
                continue;
            for (ExPolygon &expoly : intersection)
                polygons_append(intersection_with_clearance, offset(expoly, clearance_offset));
            for (LayerRegion *layerm : layerms) {
                Polygons internal = to_polygons(std::move(layerm->fill_surfaces.filter_by_type(surface_type)));
                layerm->fill_surfaces.remove_type(surface_type);
                // The clearance of the combined infill would reach into the band.
                ExPolygons cleared;
                if (light_wall_band)
                    cleared = diff_ex(intersection_with_clearance, layerm->light_wall_band);
                const Polygons clearance = light_wall_band ? to_polygons(cleared) : intersection_with_clearance;
                layerm->fill_surfaces.append(diff_ex(internal, clearance), surface_type);
                if (layerm == layerms.back()) {
                    // Apply surfaces back with adjusted depth to the uppermost layer.
                    Surface templ(surface_type, ExPolygon());
                    templ.thickness = 0.;
                    for (LayerRegion *layerm2 : layerms)
                        templ.thickness += layerm2->layer()->height;
                    templ.thickness_layers = (unsigned short)layerms.size();
                    layerm->fill_surfaces.append(intersection, templ);
                } else {
                    // Save void surfaces.
                    layerm->fill_surfaces.append(
                        intersection_ex(internal, clearance),
                        stInternalVoid);
                }
            }
        }
    }
}

// Mixed nozzle diameters, the fill half of a merge. After BambuStudio v02.09.01.70 PrintObject::combine_adaptive_infill()
// (PrintObject.cpp:5004-5700), reduced to the wall-nozzle case: a region's fill follows its wall patches.
//
// Every group-top patch [bottom_idx, top_idx] of a region extrudes the fill of its whole Z span once, on the group top,
// at the merged height. Surface types were detected on the fine grid, so each step's requirement is lifted:
//   1. the group top's own top surfaces stay top;
//   2. bridges anywhere in the span keep their type (and bridge angle) - the merged bead rests where the lowest
//      step of the span rests;
//   3. every other non-sparse surface in the span becomes solid on the group top (a top or bottom surface of a
//      lower step turns internal solid, since the span continues past it);
//   4. the rest keeps the group top's own surface (sparse infill).
// All of it is clipped to the group top's own fill area inside the patch, since the walls of the group top were
// generated on that contour. The group top's own bottom surfaces are not merged: they print at the physical layer
// height where the face is, as in Bambu (they are not part of a first band, which Edge never plans). The layers below the group top extrude nothing of the region: a region whose layer
// holds no extruding group top loses its whole fill (its walls were dropped in Layer::make_perimeters()).
//
// Edge deviations from Bambu, deliberate:
//   * Fill printed by a different nozzle than the walls (sparse_infill_filament / solid_infill_filament on another
//     diameter) is not planned on its own ladder; it follows the wall patches. Bambu plans it separately. A finer nozzle
//     printing it holds the region's slabs to its own height limit (finer_feature_limit()).
//   * Swallowed fill is removed rather than turned into stInternalVoid: Fill.cpp turns the corners between printing
//     surfaces and void surfaces into base-height solid "extensions", which would put thin coarse-nozzle solid
//     back into the swallowed footprint.
//   * Bambu's top re-detection against the next slab's footprint and its fill repair passes are not ported.
void PrintObject::combine_adaptive_infill()
{
    if (! this->print()->uses_multiple_nozzle_diameters())
        return;

    const size_t region_count = this->num_printing_regions();
    const size_t layer_count  = m_layers.size();

    struct Replacement {
        size_t     layer_idx;
        size_t     region_id;
        ExPolygons area;
        Surfaces   surfaces;
    };
    std::vector<Replacement> replacements;

    for (size_t region_id = 0; region_id < region_count; ++ region_id) {
        for (size_t layer_idx = 0; layer_idx < layer_count; ++ layer_idx) {
            m_print->throw_if_canceled();
            const LayerRegion *layerm = m_layers[layer_idx]->get_region(int(region_id));
            for (const AdaptiveMergePatch &patch : layerm->adaptive_merge_patches) {
                if (! patch.group_top || patch.area().empty() || patch.top_idx != layer_idx ||
                    patch.bottom_idx > patch.top_idx)
                    continue;
                // The group top's own bottoms (an overhang face starting on this step) stay on the fine grid at the
                // physical layer height, where the face really is: they are left out of the merged area and keep
                // their surface (BambuStudio v02.09.01.70 PrintObject.cpp:5386-5392, the "blocked" bottoms).
                Polygons own_fill;
                Polygons own_bottom;
                for (const Surface &surface : layerm->fill_surfaces.surfaces) {
                    if (surface.surface_type == stInternalVoid)
                        continue;
                    polygons_append(surface.is_bottom() ? own_bottom : own_fill, to_polygons(surface.expolygon));
                }
                ExPolygons fill_area = intersection_ex(union_ex(own_fill), patch.area());
                if (! own_bottom.empty())
                    fill_area = diff_ex(fill_area, own_bottom);
                if (fill_area.empty())
                    continue;

                Surfaces out;
                Polygons claimed;
                auto claim = [&out, &claimed, &fill_area](const Surface &templ, SurfaceType type, const ExPolygon &expolygon) {
                    ExPolygons area = intersection_ex(ExPolygons{ expolygon }, fill_area);
                    if (! claimed.empty())
                        area = diff_ex(area, claimed);
                    for (ExPolygon &piece : area) {
                        polygons_append(claimed, to_polygons(piece));
                        out.emplace_back(templ, std::move(piece));
                        out.back().surface_type = type;
                    }
                };
                // 1. The group top's own top surfaces.
                for (const Surface &surface : layerm->fill_surfaces.surfaces)
                    if (surface.surface_type == stTop)
                        claim(surface, stTop, surface.expolygon);
                // 2. Bridges of the span, lowest step first (BambuStudio collect_span_bridges()).
                for (size_t idx = patch.bottom_idx; idx <= patch.top_idx; ++ idx)
                    for (const Surface &surface : m_layers[idx]->get_region(int(region_id))->fill_surfaces.surfaces)
                        if (surface.is_bridge())
                            claim(surface, surface.surface_type, surface.expolygon);
                // 3. Every other non-sparse requirement of the span. A lower step's top or (non-bridge) bottom turns
                //    internal solid: the span continues past it, so it is no face of the slab.
                for (size_t idx = patch.bottom_idx; idx <= patch.top_idx; ++ idx)
                    for (const Surface &surface : m_layers[idx]->get_region(int(region_id))->fill_surfaces.surfaces)
                        if (surface.surface_type != stInternal && surface.surface_type != stInternalVoid)
                            claim(surface, surface.surface_type == stTop || surface.is_bottom() ? stInternalSolid : surface.surface_type,
                                  surface.expolygon);
                // 4. The rest of the group top as it was typed.
                for (const Surface &surface : layerm->fill_surfaces.surfaces)
                    if (surface.surface_type != stInternalVoid)
                        claim(surface, surface.surface_type, surface.expolygon);

                for (Surface &surface : out) {
                    surface.thickness        = patch.merged_height;
                    surface.thickness_layers = (unsigned short) (patch.top_idx - patch.bottom_idx + 1);
                }
                replacements.push_back({ layer_idx, region_id, std::move(fill_area), std::move(out) });
            }
        }
    }

    // Drop what the swallowed steps would have extruded. Everything above was read before anything was written.
    for (Layer *layer : m_layers)
        for (LayerRegion *layerm : layer->regions()) {
            if (layerm->adaptive_merge_patches.empty())
                continue;
            Polygons extruded;
            for (const AdaptiveMergePatch &patch : layerm->adaptive_merge_patches)
                if (patch.group_top && ! patch.area().empty())
                    polygons_append(extruded, to_polygons(patch.area()));
            if (extruded.empty()) {
                layerm->fill_surfaces.clear();
                continue;
            }
            const ExPolygons keep = union_ex(extruded);
            Surfaces kept;
            for (const Surface &surface : layerm->fill_surfaces.surfaces)
                for (ExPolygon &piece : intersection_ex(ExPolygons{ surface.expolygon }, keep))
                    kept.emplace_back(surface, std::move(piece));
            layerm->fill_surfaces.set(std::move(kept));
        }

    for (Replacement &replacement : replacements) {
        LayerRegion *layerm = m_layers[replacement.layer_idx]->get_region(int(replacement.region_id));
        Surfaces kept;
        for (const Surface &surface : layerm->fill_surfaces.surfaces)
            for (ExPolygon &piece : diff_ex(ExPolygons{ surface.expolygon }, replacement.area))
                kept.emplace_back(surface, std::move(piece));
        append(kept, std::move(replacement.surfaces));
        layerm->fill_surfaces.set(std::move(kept));
    }
}

// Decide which layers each wall region keeps. A larger nozzle keeps one contour out of every band and
// drops the ones below it. Bands are a per-diameter ladder shared by every region of this object that
// uses the same diameter, so two such regions never straddle each other's band boundaries. The stack
// itself is sliced at the user's layer_height; the reference nozzle is only the ratio denominator for
// those band sizes.
//
// Algorithm from BambuStudio v02.09.01.70 src/libslic3r/PrintObject.cpp:4312-4998. This is not a
// behavioural match: Bambu with a 0.2 layer-grid nozzle will merge a plate where every nozzle is 0.4;
// Edge never merges a single-diameter plate. Different reference nozzle, different band sizes, and
// Edge expands mixed virtual filaments where Bambu has no equivalent.
//
// Edge differences, all deliberate:
//   * The gate is Print::uses_multiple_nozzle_diameters(), which in Edge is pure mixed-diameter detection
//     (no multi_nozzle_diameter_mode key, no UI toggle - Lance's decision).
//   * The band reference is adaptive_band_reference_nozzle() over the plate's used WALL filaments
//     (plate_wall_filament_ids(): every object's gated wall filaments), not object_extruders() (which also
//     collects infill) and not used_printing_filaments() (which also collects supports). A finer infill-only
//     or support-only nozzle, or a wall_filament on a region whose walls are off, must not size any walls.
//     Step 3 widened this from the object's own walls to the plate's: Bambu measures every object against one
//     plate-wide grid nozzle, and an object printed entirely by the 0.8 next to a 0.4 object has to stack its
//     slabs against the 0.4's layers; with an object-local reference it would be its own reference and never
//     merge. Edge has no separate grid nozzle, so the "some filament uses a nozzle larger than D" clause cannot
//     trigger: D is the smallest nonzero diameter over the same wall list the bands are sized from.
//   * Nozzle lookups go through Edge's nozzle_diameter_for_filament(), which honors filament_nozzle_assignment,
//     nozzle_diameter_override and rack slots and never falls back to extruder 0 for a slot past the nozzle
//     count (Bambu's get_at() pitfall).
//   * Each region's window is the per-nozzle clamp adaptive_layer_height_range_for_nozzle(): the
//     nozzle that prints the band, the tightest limits where used filaments share it, never values.front(). A finer
//     nozzle that prints other lines of the region at the band's height caps it (finer_feature_limit()).
//   * The first object layer is never merged. Every merged ladder starts on layer 1, and layer 0 prints as
//     sliced. Bambu anchors the first band on the bed and then needs per-filament first-layer temperatures,
//     bed temperature, brim, skirt and the empty-first-layer check to follow a bed contact printed one or more
//     layers up; none of that exists here, so the bed contact stays a plain first layer. Instead, when only the
//     bigger nozzles print on the bed, Print::apply() raises the plate's first layer to suit them
//     (mixed_plate_bed_first_layer(), owner hand test 2026-12-02), and the ladder above it starts on layer 1 as before.
//     When the finest nozzle prints on the bed too, the first layer stays its height and Print::validate() warns.
//
// Id conventions, per the F3 precedent of PR #850: the filament ids in here are 1-based when handed to
// nozzle_diameter_for_filament() (Edge-wide convention) and 0-based everywhere else.

// 0-based wall filament ids this object actually prints walls with. Band sizing matches Bambu in using
// wall nozzles only; infill-only nozzles deliberately do not enter the ratio. The enable gates match
// PrintRegion.cpp:143 and MixedFilamentCliGates.cpp:150: wall_filament counts only when wall_loops > 0,
// and outer_wall_filament counts only when wall_loops > 0 and the override is set. Brim is not threaded
// through (default brim_type is AutoBrim, so PrintObject::has_brim() is true on every object and would
// keep a walls-off wall_filament in the set). A region with walls off whose wall_filament still names a
// finer nozzle must not coarsen the walls that do print. append_gated_feature_filament_ids is file-local
// in MixedFilamentCliGates.cpp, so this is a local loop rather than a new header.
static std::vector<unsigned int> object_wall_filament_ids(const PrintObject &object)
{
    std::vector<unsigned int> ids;
    ids.reserve(object.num_printing_regions() * 2);
    for (size_t region_id = 0; region_id < object.num_printing_regions(); ++ region_id) {
        const PrintRegionConfig &config = object.printing_region(region_id).config();
        if (config.wall_loops.value > 0) {
            if (config.wall_filament.value > 0)
                ids.emplace_back((unsigned int) config.wall_filament.value - 1);
            if (config.outer_wall_filament.value > 0)
                ids.emplace_back((unsigned int) config.outer_wall_filament.value - 1);
        }
    }
    sort_remove_duplicates(ids);
    return ids;
}

// The gated wall filaments of every object on the plate (0-based), the band reference list.
static std::vector<unsigned int> plate_wall_filament_ids(const Print &print)
{
    std::vector<unsigned int> ids;
    for (const PrintObject *object : print.objects())
        append(ids, object_wall_filament_ids(*object));
    sort_remove_duplicates(ids);
    return ids;
}

double Print::adaptive_merge_reference_nozzle() const
{
    return adaptive_band_reference_nozzle(m_config, plate_wall_filament_ids(*this));
}

// Mixed color sublayer P3 (D9): a Ratio row's painted region keeps its virtual (mixed) filament id, whose nozzle
// is no physical nozzle. Its components print through one nozzle diameter (D8, Print::validate), so the region is
// banded on that nozzle, as Bambu Studio 2.9.1 syncs a mixed slot's nozzle from its components
// (sync_mixed_filament_nozzle_diameters). Every other region, and every row outside the feature, keeps its own id.
static unsigned int adaptive_merge_region_filament(const Print &print, unsigned int wall_filament)
{
    const PrintConfig          &cfg          = print.config();
    const MixedFilamentManager &mgr          = print.mixed_filament_manager();
    const size_t                num_physical = cfg.filament_colour.size();
    if (wall_filament == 0 || !mgr.is_mixed(wall_filament, num_physical) ||
        mixed_sublayer_legacy_mode(mgr.mixed_filaments(), cfg.enable_mixed_color_sublayer.value))
        return wall_filament;
    const MixedFilament *mf = mgr.mixed_filament_from_id(wall_filament, num_physical);
    if (mf == nullptr)
        return wall_filament;
    const bool gradient = mf->gradient_enabled && mf->component_a != mf->component_b;
    if (mixed_sublayer_effective_method(mf->sublayer_method, cfg.enable_mixed_color_sublayer.value, cfg.dithering_local_z_mode.value, gradient) !=
        MixedSublayerMethod::Ratio)
        return wall_filament;
    const std::vector<MixedRatioComponent> components = mixed_ratio_components(*mf, num_physical);
    if (components.size() < 2)
        return wall_filament;
    std::vector<unsigned int> ids;
    std::vector<double>       nozzles(num_physical, 0.);
    for (size_t i = 0; i < num_physical; ++i)
        nozzles[i] = nozzle_diameter_for_filament(cfg, unsigned(i + 1));
    for (const MixedRatioComponent &c : components)
        ids.push_back(c.extruder);
    if (mixed_ratio_diameter_mismatch(ids, nozzles).mismatch())
        return wall_filament;
    return components.front().extruder;
}

// A slab prints every line of its region at the slab's height: the outer wall, the infills and the top skin too, whatever
// nozzle prints them. The lowest layer height limit among the nozzles finer than the walls' that print such a line (1-based
// `filament` tells whose it is), or 0 when none is finer. Bottom skins print on the fine grid (combine_adaptive_infill())
// and ironing has a height of its own, so neither counts.
struct FinerFeatureLimit
{
    double       max_height { 0. };
    double       nozzle { 0. };
    unsigned int filament { 0 };
};
static FinerFeatureLimit finer_feature_limit(const Print &print, const PrintRegion &region, double wall_nozzle,
                                             const std::vector<unsigned int> &used_filaments)
{
    PrintRegionConfig config = region.config();
    config.ironing_type.value            = IroningType::NoIroning;
    config.bottom_surface_filament.value = config.solid_infill_filament.value;
    std::vector<unsigned int> filaments; // 0-based
    PrintRegion::collect_object_printing_extruders(print.config(), config, false, filaments,
        print.mixed_filament_manager().total_filaments(print.config().filament_diameter.size()));
    FinerFeatureLimit out;
    for (const unsigned int id : filaments) {
        const unsigned int filament = adaptive_merge_region_filament(print, id + 1);
        const double       nozzle   = nozzle_diameter_for_filament(print.config(), filament);
        if (nozzle <= EPSILON || nozzle >= wall_nozzle - EPSILON)
            continue;
        const double max_height = adaptive_layer_height_range_for_nozzle(print.config(), filament, used_filaments).max_height;
        if (max_height > EPSILON && (out.filament == 0 || max_height < out.max_height))
            out = { max_height, nozzle, id + 1 };
    }
    return out;
}

void PrintObject::compute_adaptive_merge_groups(std::vector<double> *bed_slab_nozzles)
{
    // Re-review R2: the probe (bed_slab_nozzles set) only reads the sliced layers.
    if (bed_slab_nozzles == nullptr) {
        for (Layer *layer : m_layers)
            for (LayerRegion *layerm : layer->regions())
                layerm->adaptive_merge_patches.clear();
        m_bed_slab_thin_first_layers.clear();
        m_bed_slab_covered_filaments.clear();
        m_thin_shared_layers.clear();
        m_bed_slab_claims.clear();
        m_plate_bed_slab_nozzles_used = this->print()->plate_bed_slab_nozzles();
    }

    // Only meaningful when different nozzle diameters are present. Plate-wide is the right gate:
    // a single-diameter plate never merges, even if one object could invent a finer reference.
    if (! this->print()->uses_multiple_nozzle_diameters())
        return;

    // m_slicing_params.layer_height is the user's base step this object was sliced on, which is what a band
    // size is measured in. A caller that has not sliced yet has no grid to merge on, and m_slicing_params is
    // cleared by every invalidating step (PrintObject.cpp:1823, :1828, :1845), so refuse rather than read a
    // stale layer_height. This makes the planner safe to call from anywhere, not merely loud in a debug build.
    if (! m_slicing_params.valid)
        return;
    assert(m_slicing_params.valid);

    const PrintConfig &print_config = this->print()->config();
    const size_t       region_count = this->num_printing_regions();
    const size_t       layer_count  = m_layers.size();
    if (region_count == 0 || layer_count < 2)
        return;

    std::vector<double> layer_heights;
    layer_heights.reserve(layer_count);
    for (const Layer *layer : m_layers)
        layer_heights.emplace_back(layer->height);

    std::vector<double> region_nozzles(region_count, 0.);
    for (size_t region_id = 0; region_id < region_count; ++ region_id) {
        const PrintRegionConfig &config = this->printing_region(region_id).config();
        // wall_filament is already a 1-based config id; nozzle_diameter_for_filament() wants that
        // convention, so it is passed through unchanged. (used_printing_filaments() / object_extruders()
        // are 0-based and need +1, which adaptive_band_reference_nozzle() applies internally.)
        const unsigned int filament = adaptive_merge_region_filament(*this->print(), (unsigned int) config.wall_filament.value);
        region_nozzles[region_id] = nozzle_diameter_for_filament(print_config, filament);
    }
    // Band reference is the plate's wall nozzles only. Infill-only nozzles deliberately do not size the
    // walls: a 0.2 infill next to 0.4 walls must not coarsen those walls. wall_filament /
    // outer_wall_filament are 1-based and converted to 0-based by object_wall_filament_ids() because
    // adaptive_band_reference_nozzle() adds 1 to reach the config id.
    const double min_nozzle = adaptive_band_reference_nozzle(print_config, plate_wall_filament_ids(*this->print()));
    if (min_nozzle <= EPSILON)
        return;
    // A mixed region that is not a Ratio row (Subdivide, gradient, cadence kept on its virtual id) is never banded: its
    // Local-Z passes split one layer, not a merged band. nozzle_diameter_for_filament() now resolves a mixed filament to
    // its components' nozzle, so pin these regions to the band reference (a ladder of one), as they printed before.
    {
        const MixedFilamentManager &mgr          = this->print()->mixed_filament_manager();
        const size_t                num_physical = print_config.filament_colour.size();
        for (size_t region_id = 0; region_id < region_count; ++region_id) {
            const unsigned int wall = (unsigned int) this->printing_region(region_id).config().wall_filament.value;
            if (mgr.is_mixed(wall, num_physical) && adaptive_merge_region_filament(*this->print(), wall) == wall)
                region_nozzles[region_id] = min_nozzle;
        }
    }

    // Per-nozzle clamp: every region's window is the one of the nozzle that prints its walls, narrowed by
    // that nozzle's configured min/max layer height, tightest over the used filaments sharing it. A clamp that
    // leaves a single band height on this grid is widened (adaptive_ladder_height_range), or the ladder of an
    // odd run comes back empty and the region loses every layer above the first.
    std::vector<unsigned int> used_filaments;
    this->print()->used_printing_filaments(used_filaments);
    // Every nozzle is held to its own limit: a finer nozzle that prints other lines of the region at the slab's height (the
    // outer wall in front of 0.8 inner walls) caps the slab at the height it can lay (region_ceilings, 0 = no such nozzle).
    std::vector<AdaptiveLayerHeightRange> region_ranges(region_count);
    std::vector<double>                   region_ceilings(region_count, 0.);
    for (size_t region_id = 0; region_id < region_count; ++ region_id) {
        const PrintRegion      &region = this->printing_region(region_id);
        const FinerFeatureLimit finer  = finer_feature_limit(*this->print(), region, region_nozzles[region_id], used_filaments);
        if (finer.filament > 0)
            // The sliced layer itself always prints.
            region_ceilings[region_id] = std::max(finer.max_height, m_slicing_params.layer_height);
        region_ranges[region_id] = adaptive_ladder_height_range(
            adaptive_layer_height_range_for_nozzle(
                print_config, adaptive_merge_region_filament(*this->print(), (unsigned int) region.config().wall_filament.value),
                used_filaments),
            region_nozzles[region_id], min_nozzle, m_slicing_params.layer_height, region_ceilings[region_id]);
        // Under that limit the wall nozzle may have to print layers thinner than it can: make_perimeters() says so.
        const unsigned int wall = (unsigned int) std::max(0, region.config().wall_filament.value);
        if (bed_slab_nozzles == nullptr && finer.filament > 0 && region.config().wall_loops.value > 0 &&
            m_slicing_params.layer_height < adaptive_layer_height_range(region_nozzles[region_id]).min_height - EPSILON &&
            adaptive_layer_band_size(region_nozzles[region_id], min_nozzle, m_slicing_params.layer_height, region_ranges[region_id]) < 2 &&
            std::none_of(m_thin_shared_layers.begin(), m_thin_shared_layers.end(), [&](const ThinSharedLayers &v) {
                return v.filament == wall && v.finer_filament == finer.filament; }) &&
            std::any_of(m_layers.begin(), m_layers.end(), [region_id](const Layer *layer) {
                return ! layer->get_region(int(region_id))->raw_slices.empty(); }))
            m_thin_shared_layers.push_back({ wall, region_nozzles[region_id], finer.filament, finer.nozzle });
    }
    // The tallest slab a run too thin for its nozzle may be folded into: the nozzle's diameter, unless a finer nozzle caps it.
    auto relaxed_ceiling = [&region_nozzles, &region_ceilings](size_t region_id) {
        const double nozzle = region_nozzles[region_id];
        return region_ceilings[region_id] > EPSILON ? std::min(nozzle, region_ceilings[region_id]) : nozzle;
    };

    // A colour transition changes ownership inside a band, not the nozzle's Z ladder. Bambu Studio aligns painted ownership
    // to each band's anchor contour before planning; Edge does not. What changes owner inside a bed slab is dealt with where
    // the first band is planned (`beside_bed`) and where it takes its footprint (apply_bed_slab_claims()).
    const std::vector<uint8_t> band_tops;

    BOOST_LOG_TRIVIAL(debug) << "[adaptive_merge] layers=" << layer_count << " min_nozzle=" << min_nozzle
                             << " band_tops=none (fixed nozzle ladders)";

    // Plan every region on the fixed ladder shared by its nozzle diameter, then arbitrate the resulting
    // slabs from bottom to top. Colours never create a new ladder phase.
    struct MergeEvent {
        size_t                   region_id;
        double                   nozzle;
        AdaptiveLayerHeightRange range;
        AdaptiveLayerBand        band;
        size_t                    source_bottom_idx;
        bool                      merged;
        // A band that holds only what joins the region beside its bed slab, above the first layer.
        bool                      beside_bed { false };
    };
    std::vector<MergeEvent> events;
    auto span_height = [&layer_heights](size_t bottom_idx, size_t top_idx) {
        double height = 0.;
        for (size_t layer_idx = bottom_idx; layer_idx <= top_idx; ++ layer_idx)
            height += layer_heights[layer_idx];
        return height;
    };
    // Keep the previous slab's floor and the tail's top fixed. Borrow only enough steps from the
    // previous slab to make the tail printable, e.g. 0.5 + 0.1 becomes 0.4 + 0.2 for a 0.8 nozzle.
    // Callers try this only once growing a neighbour inside the preferred window has failed.
    // A slab resting on the bed belongs to the first band and never donates steps. Its top can still grow: absorb()
    // lifts it over a tail too thin to print on its own (a 0.5 mm part on a 0.8 prints one 0.5 slab).
    auto split_before_tail = [&](size_t bottom_idx, size_t previous_top_idx, size_t tail_top_idx,
                                 const AdaptiveLayerHeightRange &range, size_t &split_top_idx) {
        if (bottom_idx == 0 || bottom_idx >= previous_top_idx || previous_top_idx >= tail_top_idx)
            return false;
        double tail_height = span_height(previous_top_idx + 1, tail_top_idx);
        if (tail_height >= range.min_height - EPSILON)
            return false;
        size_t tail_bottom_idx = previous_top_idx + 1;
        while (tail_bottom_idx > bottom_idx && tail_height < range.min_height - EPSILON)
            tail_height += layer_heights[-- tail_bottom_idx];
        if (tail_bottom_idx == bottom_idx || ! range.contains(tail_height) ||
            ! range.contains(span_height(bottom_idx, tail_bottom_idx - 1)))
            return false;
        split_top_idx = tail_bottom_idx - 1;
        return true;
    };
    // A run of steps a region owns that no band of its nozzle could take. It is carried to the end of
    // planning as an explicit record instead of being suppressed right away, because absorbing it needs to
    // know the space the other nozzles occupy. Recovering it afterwards by subtracting the planned
    // extrusions from the raw slices would also report the hairline by which every step inside a band
    // differs from that band's anchor contour, and those hairlines are not holes.
    struct PendingOrphan {
        size_t                   region_id;
        AdaptiveLayerHeightRange range;
        // The relaxed ceiling, 1.0D or the limit of a finer nozzle printing in the region. Passing the preferred 0.7D is
        // the last resort before giving the run away.
        double                   max_height;
        size_t                   bottom_idx;
        size_t                   top_idx;
        // "no-band" - no band of this nozzle covers the step. "too-thin" - a band covers it, but everything
        // under the step is occupied and the clear span left is thinner than this nozzle can extrude.
        const char              *source;
        // What was lost. Recovery takes back only the column over it, so the rest of the slab that takes it
        // keeps its own span.
        ExPolygons               area;
        // A too-thin bottom face resting on nothing. It is dropped rather than absorbed: the slab above keeps
        // its own floor, and the step above the face is typed as the bridge over it instead.
        bool                     floating { false };
    };
    std::vector<PendingOrphan> pending_orphans;
    auto region_band_size = [&](size_t region_id) {
        const double                   nozzle    = region_nozzles[region_id];
        const AdaptiveLayerHeightRange range     = region_ranges[region_id];
        size_t                         band_size = adaptive_layer_band_size(nozzle, min_nozzle, m_slicing_params.layer_height, range);
        // H3C fix (2026-11-06): a process chosen for this coarser nozzle sets its slab height (its own layer height in whole
        // base layers, in the same window) instead of the size ratio. The finest nozzle keeps printing the plate's layer height.
        if (nozzle > min_nozzle + EPSILON)
            band_size = nozzle_process_band_size(
                nozzle_layer_height_for_filament(print_config, adaptive_merge_region_filament(*this->print(), (unsigned int) this->printing_region(region_id).config().wall_filament.value)),
                band_size, m_slicing_params.layer_height, range.min_height, range.max_height);
        return band_size;
    };
    // Owner go 2026-12-02: a nozzle that prints on layer 0 when that layer is too thin for it instead prints a bed slab
    // of about half its diameter (adaptive_first_slab_top()), Bambu's first band anchored at the object base. "Too thin"
    // and the slab height are read against what the nozzle can extrude (adaptive_layer_height_range()), not against the
    // ladder window: a configured min layer height above the first layer is no reason to merge it. The slab never
    // reaches above the region's own material from the bed up: a part shorter than the slab would grow to the slab
    // height (a part thinner than the nozzle's minimum keeps its as-sliced first layer, and the warning). A region whose
    // nozzle prints every layer as sliced (band size 1) has no slab.
    auto region_first_slab_top = [&](size_t region_id, size_t band_size) -> size_t {
        const double nozzle = region_nozzles[region_id];
        // A region that prints with another nozzle size as well gets none, as Print::validate() says (thin_shared_region).
        if (nozzle <= EPSILON || band_size < 2 || ! this->bed_slab_allowed() || region_ceilings[region_id] > EPSILON)
            return 0;
        size_t bed_run = 0;
        while (bed_run < layer_count && ! m_layers[bed_run]->get_region(region_id)->raw_slices.empty())
            ++ bed_run;
        return bed_run > 1 ? adaptive_first_slab_top(std::vector<double>(layer_heights.begin(), layer_heights.begin() + bed_run),
                                                     nozzle, adaptive_layer_height_range(nozzle)) : 0;
    };
    // Named by make_perimeters(): this region prints ground on the bed thinner than its nozzle lays well.
    auto note_thin_first_layer = [&](size_t region_id) {
        const unsigned int filament = unsigned(std::max(0, this->printing_region(region_id).config().wall_filament.value));
        if (std::none_of(m_bed_slab_thin_first_layers.begin(), m_bed_slab_thin_first_layers.end(),
                         [filament](const std::pair<unsigned int, double> &v) { return v.first == filament; }))
            m_bed_slab_thin_first_layers.emplace_back(filament, region_nozzles[region_id]);
    };
    // Review S4: one nozzle keeps one ladder. Once any region of a nozzle prints a bed slab, every region of that nozzle
    // (a shorter part on the bed, a part that starts above the bed) and its support (SupportMergePlan.cpp, which takes
    // the slab over the whole stack the same way) continue the ladder above the nozzle's full slab. A nozzle without a
    // bed slab keeps its ladder from layer 1, as before.
    // Re-review R2: one ladder per nozzle for the whole plate. Print::process() collects the nozzles any object gives a
    // bed slab (the probe below) before the first object plans, and every object without a raft takes the slab phase
    // for those nozzles too, with its walls here and its support (SupportMergePlan.cpp) alike.
    std::vector<std::pair<double, size_t>> nozzle_slab_tops;
    auto add_slab_nozzle = [&](double nozzle) {
        if (nozzle <= EPSILON || std::any_of(nozzle_slab_tops.begin(), nozzle_slab_tops.end(),
                                             [nozzle](const std::pair<double, size_t> &v) { return std::abs(v.first - nozzle) < EPSILON; }))
            return;
        nozzle_slab_tops.emplace_back(nozzle, adaptive_first_slab_top(layer_heights, nozzle, adaptive_layer_height_range(nozzle)));
    };
    for (size_t region_id = 0; region_id < region_count; ++ region_id)
        if (region_first_slab_top(region_id, region_band_size(region_id)) > 0)
            add_slab_nozzle(region_nozzles[region_id]);
    if (bed_slab_nozzles != nullptr) {
        // Support set to a filament whose nozzle the first layer is too thin for slabs from the bed (D3).
        if (this->bed_slab_allowed() && (m_config.enable_support.value || m_config.enforce_support_layers.value > 0) &&
            m_config.support_filament.value > 0) {
            const double nozzle = nozzle_diameter_for_filament(print_config, (unsigned int) m_config.support_filament.value);
            if (nozzle > EPSILON && adaptive_first_slab_top(layer_heights, nozzle, adaptive_layer_height_range(nozzle)) > 0)
                add_slab_nozzle(nozzle);
        }
        for (const auto &[nozzle, top] : nozzle_slab_tops)
            if (top > 0)
                bed_slab_nozzles->emplace_back(nozzle);
        return;
    }
    if (this->bed_slab_allowed())
        for (double nozzle : this->print()->plate_bed_slab_nozzles())
            add_slab_nozzle(nozzle);
    auto nozzle_slab_top = [&nozzle_slab_tops](double nozzle) -> size_t {
        for (const auto &[n, top] : nozzle_slab_tops)
            if (std::abs(n - nozzle) < EPSILON)
                return top;
        return 0;
    };
    for (size_t region_id = 0; region_id < region_count; ++ region_id) {
        const double nozzle = region_nozzles[region_id];
        if (nozzle <= EPSILON)
            continue;
        const AdaptiveLayerHeightRange range = region_ranges[region_id];
        const size_t band_size = region_band_size(region_id);

        std::vector<unsigned char> has_material(layer_count, 0);
        for (size_t layer_idx = 0; layer_idx < layer_count; ++ layer_idx)
            has_material[layer_idx] = ! m_layers[layer_idx]->get_region(region_id)->raw_slices.empty();

        // Review S5: a bed region whose first layer is too thin for its nozzle and that gets no bed slab (a one layer run
        // from the bed, a band size of 1, a part thinner than the nozzle's minimum). make_perimeters() warns unless the
        // plate's first layer check (Print::validate()) already does.
        if (has_material[0] && this->bed_slab_allowed() &&
            layer_heights[0] < adaptive_layer_height_range(nozzle).min_height - EPSILON &&
            region_first_slab_top(region_id, band_size) == 0) {
            note_thin_first_layer(region_id);
        }

        if (band_size < 2) {
            // This nozzle extrudes the slicing grid itself, so it prints every layer exactly as sliced.
            for (size_t layer_idx = 0; layer_idx < layer_count; ++ layer_idx)
                if (has_material[layer_idx])
                    events.push_back({ region_id, nozzle, range,
                                       { layer_idx, layer_idx, layer_heights[layer_idx] },
                                       layer_idx, false });
            BOOST_LOG_TRIVIAL(debug) << "[adaptive_merge] region=" << region_id << " nozzle=" << nozzle
                                     << " band_size=1 -> prints every layer";
            continue;
        }

        // One diameter owns one ladder. Region/colour start layers do not create a new phase.
        // Edge: layer 0 is the bed contact and prints as sliced (a fixed-grid event below), and the ladder starts on
        // layer 1, or above the nozzle's bed slab (region_first_slab_top(), nozzle_slab_tops above). The slab takes the
        // first layer settings (LayerRegion::bed_slab()).
        const size_t first_slab_top = region_first_slab_top(region_id, band_size);
        std::vector<AdaptiveLayerBand> bands = build_adaptive_layer_ladder(layer_heights, band_size, range, band_tops, first_slab_top,
                                                                           nozzle_slab_top(nozzle));

        std::vector<AdaptiveLayerBand> live_bands;
        std::vector<unsigned char>     covered(layer_count, 0);
        covered[0] = 1;
        if (has_material[0] && first_slab_top == 0)
            events.push_back({ region_id, nozzle, range, { 0, 0, layer_heights[0] }, 0, false });
        for (const AdaptiveLayerBand &band : bands) {
            AdaptiveLayerBand live = band;
            // The first band is a snapshot of the object base and keeps its grid top whatever it holds.
            if (band.bottom_idx != 0 &&
                ! pull_adaptive_band_top_to_material(live, layer_heights, range, has_material))
                continue;
            for (size_t layer_idx = live.bottom_idx; layer_idx <= live.top_idx; ++ layer_idx)
                covered[layer_idx] = 1;
            live_bands.emplace_back(live);
        }

        // Layers this region owns that no band covers: a colour tail ending inside a band, or a step the
        // ladder had to bridge with a single-layer group. A run the nozzle can extrude gets bands of its own.
        // Printing a thinner one as sliced is what put a 0.1 mm extrusion under a 0.6 nozzle, so it is folded
        // into a neighbouring band while that band's height stays printable, and otherwise recorded as an
        // orphan for the resolution pass below.
        std::string orphans;
        for (size_t layer_idx = 0; layer_idx < layer_count; ) {
            if (covered[layer_idx] || ! has_material[layer_idx]) {
                ++ layer_idx;
                continue;
            }
            size_t run_top = layer_idx;
            while (run_top + 1 < layer_count && ! covered[run_top + 1] && has_material[run_top + 1])
                ++ run_top;
            orphans += "[" + std::to_string(layer_idx) + "," + std::to_string(run_top) + "]";

            // A run this nozzle can extrude on its own is not thin, it is just off the ladder: 0.1 under a 0.4
            // nozzle. It is cut into printable bands of its own, which then go through arbitration like every
            // other band. Only a run thinner than one extrusion is left to the repairs below.
            std::vector<std::pair<size_t, size_t>> own_bands;
            if (split_adaptive_layer_span(layer_heights, layer_idx, run_top, band_size, range, own_bands)) {
                for (const std::pair<size_t, size_t> &own : own_bands)
                    live_bands.push_back({ own.first, own.second, span_height(own.first, own.second) });
                for (size_t idx = layer_idx; idx <= run_top; ++ idx)
                    covered[idx] = 1;
                layer_idx = run_top + 1;
                continue;
            }

            AdaptiveLayerBand *below = nullptr;
            AdaptiveLayerBand *above = nullptr;
            for (AdaptiveLayerBand &band : live_bands) {
                if (layer_idx > 0 && band.top_idx == layer_idx - 1)
                    below = &band;
                if (band.bottom_idx == run_top + 1)
                    above = &band;
            }
            // Growing the band above pulls its floor down; growing the one below lifts this colour's top face
            // by the run. Either keeps the material, so prefer them over giving the run away. The band above
            // goes first: it keeps its group top, so no new print Z appears off the ladder.
            auto absorb = [&](double ceiling) {
                if (above != nullptr) {
                    const double height = span_height(layer_idx, above->top_idx);
                    if (height >= range.min_height - EPSILON && height <= ceiling + EPSILON) {
                        above->bottom_idx    = layer_idx;
                        above->merged_height = height;
                        return true;
                    }
                }
                if (below != nullptr) {
                    const double height = span_height(below->bottom_idx, run_top);
                    if (height >= range.min_height - EPSILON && height <= ceiling + EPSILON) {
                        below->top_idx       = run_top;
                        below->merged_height = height;
                        return true;
                    }
                }
                return false;
            };
            // Re-cut the band below and the run into two slabs inside the window, keeping both outer faces.
            auto split = [&]() {
                size_t split_top_idx;
                if (below == nullptr ||
                    ! split_before_tail(below->bottom_idx, below->top_idx, run_top, range, split_top_idx))
                    return false;
                below->top_idx       = split_top_idx;
                below->merged_height = span_height(below->bottom_idx, split_top_idx);
                // Invalidates below and above, so nothing may follow a successful split.
                live_bands.push_back({ split_top_idx + 1, run_top, span_height(split_top_idx + 1, run_top) });
                return true;
            };
            // Heights inside the preferred window come first, and a whole slab before a cut one: both neighbours
            // are offered the preferred ceiling, then the run may be re-cut with the band below, and only then
            // may a neighbour grow to the relaxed ceiling. Same order as the orphan resolution below.
            if (absorb(range.max_height) || split() || absorb(relaxed_ceiling(region_id)))
                for (size_t idx = layer_idx; idx <= run_top; ++ idx)
                    covered[idx] = 1;
            else {
                Polygons run_area;
                for (size_t idx = layer_idx; idx <= run_top; ++ idx)
                    polygons_append(run_area, to_polygons(m_layers[idx]->get_region(region_id)->raw_slices));
                pending_orphans.push_back({ region_id, range, relaxed_ceiling(region_id), layer_idx, run_top, "no-band",
                                            union_ex(run_area) });
            }
            layer_idx = run_top + 1;
        }

        // The bed slab keeps the layer-0 contour, but it takes the ladder's steps up to its top. What joins the region
        // beside that contour within those steps (paint that begins just above the bed) stands on the layers another
        // nozzle prints there, so it gets bands of its own; no other band reaches down to it.
        if (first_slab_top > 0) {
            Polygons above;
            for (size_t layer_idx = 1; layer_idx <= first_slab_top; ++ layer_idx)
                polygons_append(above, to_polygons(m_layers[layer_idx]->get_region(region_id)->raw_slices));
            ExPolygons beside = adaptive_printable_core(
                diff_ex(union_ex(above), m_layers.front()->get_region(region_id)->raw_slices), nozzle);
            if (! beside.empty()) {
                std::vector<std::pair<size_t, size_t>> beside_bands;
                if (split_adaptive_layer_span(layer_heights, 1, first_slab_top, band_size, range, beside_bands))
                    for (const std::pair<size_t, size_t> &own : beside_bands)
                        events.push_back({ region_id, nozzle, range, { own.first, own.second, span_height(own.first, own.second) },
                                           own.first, true, true });
                else
                    pending_orphans.push_back({ region_id, range, relaxed_ceiling(region_id), 1, first_slab_top, "no-band",
                                                std::move(beside) });
            }
        }

        std::string span;
        for (const AdaptiveLayerBand &band : live_bands) {
            span += "[" + std::to_string(band.bottom_idx) + "," + std::to_string(band.top_idx) + "]";
            events.push_back({ region_id, nozzle, range, band, band.bottom_idx, true });
        }

        BOOST_LOG_TRIVIAL(debug) << "[adaptive_merge] region=" << region_id << " nozzle=" << nozzle
                                 << " band_size=" << band_size
                                 << " range=[" << range.min_height << "," << range.max_height << "]"
                                 << " bands=" << live_bands.size() << " " << span
                                 << " orphans=" << (orphans.empty() ? "none" : orphans);
    }
    // Bottom to top for merged slabs. Outside the layer-0 reservation of a first band, fixed-grid events are
    // registered as immutable occupancy before this arbitration, so a coarse band cannot claim a layer that
    // a fine nozzle will extrude later. Where two merged ladders start together the coarser one still wins.
    std::stable_sort(events.begin(), events.end(), [](const MergeEvent &lhs, const MergeEvent &rhs) {
        if (lhs.band.bottom_idx != rhs.band.bottom_idx)
            return lhs.band.bottom_idx < rhs.band.bottom_idx;
        if (std::abs(lhs.nozzle - rhs.nozzle) > EPSILON)
            return lhs.nozzle > rhs.nozzle;
        if (lhs.band.top_idx != rhs.band.top_idx)
            return lhs.band.top_idx < rhs.band.top_idx;
        return lhs.region_id < rhs.region_id;
    });

    // Physical occupancy on the fine slicing grid. A merged patch occupies every step of its Z span even
    // though its G-code is emitted only on the group-top layer.
    std::vector<ExPolygons> occupied(layer_count);
    auto occupy = [&occupied](size_t layer_idx, const ExPolygons &area) {
        if (area.empty())
            return;
        Polygons combined = to_polygons(occupied[layer_idx]);
        polygons_append(combined, to_polygons(area));
        occupied[layer_idx] = union_ex(combined);
    };
    // Resolved slabs, kept in planning order until the orphan resolution below can no longer change them.
    struct PlannedPatch {
        size_t             region_id;
        // The band's planned floor. Marker copies start here even when the patch itself was clipped higher.
        size_t             store_bottom_idx;
        AdaptiveMergePatch patch;
    };
    std::vector<PlannedPatch> planned;

    // The first coarse band is anchored to its true layer-0 contour, which owns that footprint throughout
    // the band. Reserve it before registering fixed-grid regions; later coarse bands still yield to those
    // immutable fine-nozzle extrusions.
    std::vector<ExPolygons> first_band_reservations(layer_count);
    for (const MergeEvent &event : events) {
        if (! event.merged || event.band.bottom_idx != 0)
            continue;
        const ExPolygons &anchor = m_layers.front()->get_region(event.region_id)->raw_slices;
        if (anchor.empty())
            continue;
        for (size_t layer_idx = 0; layer_idx <= event.band.top_idx; ++ layer_idx) {
            Polygons combined = to_polygons(first_band_reservations[layer_idx]);
            polygons_append(combined, to_polygons(anchor));
            first_band_reservations[layer_idx] = union_ex(combined);
        }
    }

    // Fixed-grid regions are emitted exactly as sliced and have no later clipping pass. Register their
    // unreserved footprint first, including events whose layer lies inside a non-first merged band's span.
    for (const MergeEvent &event : events) {
        if (event.merged)
            continue;
        ExPolygons area = m_layers[event.band.top_idx]->get_region(event.region_id)->raw_slices;
        if (! first_band_reservations[event.band.top_idx].empty())
            area = diff_ex(area, first_band_reservations[event.band.top_idx]);
        occupy(event.band.top_idx, area);
    }

    for (const MergeEvent &event : events) {
        m_print->throw_if_canceled();
        const size_t region_id = event.region_id;
        if (! event.merged)
            continue;

        const AdaptiveLayerBand &band       = event.band;
        const bool               first_band = band.bottom_idx == 0;
        // Planning already resolved the top against the material this region owns.
        const AdaptiveLayerBand &live = band;
        if (first_band && m_layers.front()->get_region(region_id)->raw_slices.empty()) {
            AdaptiveMergePatch patch;
            patch.bottom_idx    = live.bottom_idx;
            patch.top_idx       = live.top_idx;
            patch.merged_height = live.merged_height;
            patch.set_area({});
            for (size_t layer_idx = live.bottom_idx; layer_idx <= live.top_idx; ++ layer_idx) {
                AdaptiveMergePatch stored = patch;
                stored.group_top = layer_idx == live.top_idx;
                m_layers[layer_idx]->get_region(region_id)->adaptive_merge_patches.emplace_back(std::move(stored));
            }
            continue;
        }
        // The first band is a snapshot of the true first layer. Later bands use their top contour.
        const size_t anchor_idx  = first_band ? 0 : live.top_idx;
        const ExPolygons  anchor = m_layers[anchor_idx]->get_region(region_id)->raw_slices;
        const double top_area    = ::Slic3r::area(anchor) * SCALING_FACTOR * SCALING_FACTOR;

        // A band shows one contour over its whole Z span, so a volume whose top face falls inside the band
        // is not in that contour at all: on the steps it does occupy it would be neither walled nor filled.
        // Give what ends inside the band its own group top, on the highest step where it still exists.
        //
        // The fringe by which a shrinking shape - a cone, a dome - exceeds the contour above it is not such a
        // volume: it cannot hold a bead, and the ladder has always accepted it as inherent underfill. Only
        // what this nozzle could really lay a bead into is worth a ceiling of its own.
        //
        // The first band is excluded. Its anchor is the object base by design, and pulling side-wall
        // material up into it is exactly what that choice exists to prevent. Only a part of that base whose
        // top face lies inside the band (the thin end of a wedge) gets a lower top. Lower than this nozzle lays well it
        // still prints, and is named: the same as a part one layer high on the bed (review S5).
        struct Slab {
            size_t     top_idx;
            ExPolygons area;
        };
        std::vector<Slab> slabs { { live.top_idx, anchor } };
        if (! first_band) {
            Polygons inside;
            for (size_t layer_idx = live.bottom_idx; layer_idx < live.top_idx; ++ layer_idx)
                polygons_append(inside, to_polygons(m_layers[layer_idx]->get_region(region_id)->raw_slices));
            ExPolygons ends_inside =
                adaptive_printable_core(diff_ex(union_ex(inside), anchor), event.nozzle);
            // Top down, so each piece is claimed by the highest step it still exists on.
            for (size_t layer_idx = live.top_idx; layer_idx-- > live.bottom_idx && ! ends_inside.empty();) {
                ExPolygons here = adaptive_printable_core(
                    intersection_ex(ends_inside, m_layers[layer_idx]->get_region(region_id)->raw_slices),
                    event.nozzle);
                if (here.empty())
                    continue;
                ends_inside = diff_ex(ends_inside, here);
                slabs.push_back({ layer_idx, std::move(here) });
            }
        } else {
            ExPolygons ends_inside = adaptive_printable_core(diff_ex(anchor, m_layers[live.top_idx]->lslices), event.nozzle);
            for (size_t layer_idx = live.top_idx; layer_idx-- > 0 && ! ends_inside.empty();) {
                ExPolygons here = adaptive_printable_core(intersection_ex(ends_inside, m_layers[layer_idx]->lslices), event.nozzle);
                if (here.empty())
                    continue;
                ends_inside        = diff_ex(ends_inside, here);
                slabs.front().area = diff_ex(slabs.front().area, here);
                slabs.push_back({ layer_idx, std::move(here) });
                if (span_height(0, layer_idx) < adaptive_layer_height_range(event.nozzle).min_height - EPSILON)
                    note_thin_first_layer(region_id);
            }
        }

        std::vector<AdaptiveMergePatch> patches;
        // Too-thin orphans recorded for this band, kept to decide whether the empty marker is still needed.
        struct BandOrphan {
            size_t     bottom_idx;
            size_t     top_idx;
            ExPolygons area;
        };
        std::vector<BandOrphan> band_orphans;
        for (const Slab &slab : slabs) {
            ExPolygons area = occupied[slab.top_idx].empty() ?
                slab.area : diff_ex(slab.area, occupied[slab.top_idx]);
            // Beside a bed slab a sloped wall leaves a rim too narrow for a bead: underfill, as inside the ladder.
            if (event.beside_bed)
                area = adaptive_printable_core(std::move(area), event.nozzle);

            // Partition the XY footprint by the highest occupied step underneath it. Every piece keeps this
            // slab's group top, but starts immediately above its own local obstruction. This avoids both
            // overlap and the gap that would result from raising the complete patch for a partial conflict.
            ExPolygons assigned;
            // The first step whose clear span is too thin to extrude. From there up this slab can place
            // nothing, so whatever footprint is still unassigned has lost its owner.
            size_t     thin_bottom_idx = slab.top_idx + 1;
            // A merged extrusion is laid onto whatever is below its floor, so it cannot reach down into a step
            // that holds no object material under its footprint: a colour starting on a bridge in the middle
            // of a band would otherwise hang below the real bottom face. The first band rests on the bed.
            // Fringes too narrow to hold a bead of this nozzle are the usual underfill of a sloped wall.
            //
            // Only a face too thin for this nozzle is held off, and then dropped as an orphan. A face that could be
            // extruded on its own is not cut out of the slab: a patch of its own would wall it off from the
            // material it rests against, so it hangs from the band floor with the rest of the contour.
            std::vector<ExPolygons> unsupported(slab.top_idx + 1);
            if (! first_band && ! area.empty()) {
                Polygons thin_faces;
                for (size_t layer_idx = live.bottom_idx; layer_idx < slab.top_idx; ++ layer_idx) {
                    unsupported[layer_idx] = adaptive_printable_pieces(
                        diff_ex(area, m_layers[layer_idx]->lslices), event.nozzle);
                    // Missing on this step, so it starts on the step above at the earliest.
                    if (span_height(layer_idx + 1, slab.top_idx) < event.range.min_height - EPSILON)
                        polygons_append(thin_faces, to_polygons(unsupported[layer_idx]));
                }
                const ExPolygons thin_area = union_ex(thin_faces);
                for (size_t layer_idx = live.bottom_idx; layer_idx < slab.top_idx; ++ layer_idx)
                    unsupported[layer_idx] = thin_area.empty() ? ExPolygons{} : adaptive_printable_pieces(
                        intersection_ex(unsupported[layer_idx], thin_area), event.nozzle);
            }
            for (size_t bottom_idx = live.bottom_idx; bottom_idx <= slab.top_idx && ! area.empty(); ++ bottom_idx) {
                const double height = span_height(bottom_idx, slab.top_idx);
                // A band that absorbed an orphan may exceed the preferred 0.7D ceiling. Keep the same 1.0D
                // ceiling used when it was accepted; otherwise it is turned into an empty patch here.
                if (height > relaxed_ceiling(region_id) + EPSILON)
                    continue;
                // Review N6: the bed slab was sized against what the nozzle can extrude, not the ladder window.
                // A face of the bed slab that ends lower has nothing to join: it prints as thin as it is.
                const bool low_bed_face = first_band && bottom_idx == 0 && slab.top_idx < live.top_idx;
                if (! low_bed_face && height < (first_band ? adaptive_layer_height_range(event.nozzle).min_height : event.range.min_height) - EPSILON) {
                    thin_bottom_idx = bottom_idx;
                    break;
                }

                Polygons blockers;
                for (size_t layer_idx = bottom_idx; layer_idx < slab.top_idx; ++ layer_idx) {
                    polygons_append(blockers, to_polygons(occupied[layer_idx]));
                    polygons_append(blockers, to_polygons(unsupported[layer_idx]));
                }
                ExPolygons clear = blockers.empty() ? area : diff_ex(area, union_ex(blockers));
                if (! assigned.empty())
                    clear = diff_ex(clear, assigned);
                if (clear.empty())
                    continue;

                AdaptiveMergePatch patch;
                patch.bottom_idx    = bottom_idx;
                patch.top_idx       = slab.top_idx;
                patch.merged_height = height;
                patch.set_area(std::move(clear));
                Polygons combined = to_polygons(assigned);
                polygons_append(combined, to_polygons(patch.area()));
                assigned = union_ex(combined);
                patches.emplace_back(std::move(patch));
            }

            // Steps the partition had to give up on are the second way a step loses its owner: a slab does
            // cover them, but everything underneath is occupied and the clear span left is below this
            // nozzle's minimum. Recorded for the same reason as a step no band could take - the alternative
            // is rediscovering it later from the raw slices, where it cannot be told from a fringe.
            const ExPolygons unassigned = diff_ex(area, assigned);
            if (thin_bottom_idx <= slab.top_idx && ! unassigned.empty()) {
                const bool floating = thin_bottom_idx > 0 && ! adaptive_printable_pieces(
                    diff_ex(unassigned, m_layers[thin_bottom_idx - 1]->lslices), event.nozzle).empty();
                pending_orphans.push_back({ region_id, event.range, relaxed_ceiling(region_id),
                                            thin_bottom_idx, slab.top_idx, "too-thin", unassigned, floating });
                band_orphans.push_back({ thin_bottom_idx, slab.top_idx, unassigned });
            }

            BOOST_LOG_TRIVIAL(debug) << "[adaptive_merge] region=" << region_id
                                     << " band=[" << band.bottom_idx << "," << band.top_idx << "]"
                                     << " slab=[" << live.bottom_idx << "," << slab.top_idx << "]"
                                     << (slab.top_idx == live.top_idx ? " anchor" : " local_top")
                                     << " raw_area="
                                     << ::Slic3r::area(slab.area) * SCALING_FACTOR * SCALING_FACTOR
                                     << " after_occupied="
                                     << ::Slic3r::area(area) * SCALING_FACTOR * SCALING_FACTOR
                                     << " unassigned="
                                     << ::Slic3r::area(unassigned) * SCALING_FACTOR * SCALING_FACTOR
                                     << " thin_from=" << (thin_bottom_idx > slab.top_idx ?
                                                          std::string("none") : std::to_string(thin_bottom_idx))
                                     << (area.empty() ? " DROPPED" : " KEPT");
        }

        // The empty marker suppresses the whole region over the band. It can be left out only when every piece
        // of material the region holds inside the band belongs to one of its too-thin orphans: orphan resolution
        // then absorbs or suppresses all of it, while the marker would void the orphan's own fill (a bridge,
        // say) before the slab absorbing it could lift it. Anything else - material under another nozzle's
        // occupancy, a fringe no slab took - would otherwise fall back to the base layer height.
        bool orphans_own_band = ! band_orphans.empty();
        for (size_t layer_idx = live.bottom_idx; layer_idx <= live.top_idx && orphans_own_band; ++ layer_idx) {
            const ExPolygons &raw = m_layers[layer_idx]->get_region(region_id)->raw_slices;
            if (raw.empty())
                continue;
            Polygons owned;
            for (const BandOrphan &orphan : band_orphans)
                if (orphan.bottom_idx <= layer_idx && layer_idx <= orphan.top_idx)
                    polygons_append(owned, to_polygons(orphan.area));
            // Only numerical slivers between the two polygonisations may be left over.
            orphans_own_band = ! owned.empty() &&
                opening_ex(diff_ex(raw, union_ex(owned)), float(scale_(0.01))).empty();
        }
        // A bed band whose every face ended lower holds no patch on its upper steps either.
        const bool only_lower_tops = first_band && ! patches.empty() &&
            std::none_of(patches.begin(), patches.end(), [&live](const AdaptiveMergePatch &patch) { return patch.top_idx == live.top_idx; });
        if ((patches.empty() && ! orphans_own_band) || only_lower_tops) {
            AdaptiveMergePatch patch;
            patch.bottom_idx    = live.bottom_idx;
            patch.top_idx       = live.top_idx;
            patch.merged_height = live.merged_height;
            patch.set_area({});
            patches.emplace_back(std::move(patch));
        }

        BOOST_LOG_TRIVIAL(debug) << "[adaptive_merge] region=" << region_id
                                 << " band=[" << band.bottom_idx << "," << band.top_idx << "]"
                                 << " live=[" << live.bottom_idx << "," << live.top_idx << "]"
                                 << " top_raw_area=" << top_area
                                 << " slabs=" << slabs.size()
                                 << " patches=" << patches.size();

        for (AdaptiveMergePatch &patch : patches) {
            for (size_t layer_idx = patch.bottom_idx; layer_idx <= patch.top_idx; ++ layer_idx)
                occupy(layer_idx, patch.area());

            // Held back until orphan resolution below has had its say: it may still drop a slab's floor,
            // and the marker layers under a locally clipped patch have to grow with it.
            planned.push_back({ region_id, event.source_bottom_idx, std::move(patch) });
        }
    }

    // Resolve the runs recorded while planning, in the same order as a run is resolved during planning:
    // heights inside the preferred window come first, a whole slab before a cut one, and the relaxed 1.0D
    // ceiling is the last resort before giving the run away.
    //   1. the slab above lowers its floor over the run, within 0.7D;
    //   2. the slab below lifts its top over the run, within 0.7D;
    //   3. the run is re-cut with the slab below into two slabs inside the window;
    //   4. as 1. and 2., up to the relaxed ceiling.
    // A floating face skips all of them: the slab above keeps its floor and bridges over it.
    //
    // A run nobody can absorb keeps its empty group top. That marker is the established "nothing is
    // extruded here": it clears the perimeters and makes combine_adaptive_infill() void the fill, so the
    // step cannot fall back to a base-grid extrusion this nozzle is unable to lay down.
    enum class Recovery { FromAbove, FromBelow, Split };
    for (const PendingOrphan &orphan : pending_orphans) {
        m_print->throw_if_canceled();
        ExPolygons remaining = orphan.area;

        // Take the run back column by column into a slab of its region touching it. Only the column over the
        // lost footprint changes; the rest of that slab keeps its own span.
        //   FromAbove - the slab above lowers the column's floor to the run's bottom, keeping its group top.
        //   FromBelow - the slab below lifts the column's top to the run's top, keeping its floor.
        //   Split     - the column is re-cut with the slab below into two slabs inside the window, keeping
        //               the slab's floor and the run's top.
        // A slab resting on the bed belongs to the first band, whose height is fixed; it is never lifted or cut.
        auto recover = [&](Recovery mode, double ceiling) {
            const size_t planned_count = planned.size();
            for (size_t planned_idx = 0; planned_idx < planned_count && ! remaining.empty(); ++ planned_idx) {
                PlannedPatch &donor = planned[planned_idx];
                if (donor.region_id != orphan.region_id || donor.patch.area().empty())
                    continue;
                if (mode == Recovery::FromAbove ? donor.patch.bottom_idx != orphan.top_idx + 1 :
                        donor.patch.bottom_idx == 0 || donor.patch.top_idx + 1 != orphan.bottom_idx)
                    continue;
                size_t split_top_idx = 0;
                if (mode == Recovery::Split) {
                    if (! split_before_tail(donor.patch.bottom_idx, donor.patch.top_idx, orphan.top_idx,
                                            orphan.range, split_top_idx))
                        continue;
                } else if (mode == Recovery::FromAbove ?
                               span_height(orphan.bottom_idx, donor.patch.top_idx) > ceiling + EPSILON :
                               span_height(donor.patch.bottom_idx, orphan.top_idx) > ceiling + EPSILON)
                    continue;

                m_print->throw_if_canceled();
                ExPolygons recovered = intersection_ex(donor.patch.area(), remaining);
                // The column has to exist on every step from where a new group top starts: the run's bottom, or
                // the split when cut, where the lower slab now ends and shows its contour. Below that the donor
                // already holds it. Only the run is checked against other occupancy: the donor owns its own steps.
                // A nozzle cannot dip below an extrusion standing on the run, so a conflict only removes its own
                // part of the column.
                const size_t check_from = mode == Recovery::Split ? split_top_idx : orphan.bottom_idx;
                for (size_t idx = check_from; idx <= orphan.top_idx && ! recovered.empty(); ++ idx) {
                    recovered = intersection_ex(recovered, m_layers[idx]->get_region(orphan.region_id)->raw_slices);
                    if (idx >= orphan.bottom_idx && ! occupied[idx].empty())
                        recovered = diff_ex(recovered, occupied[idx]);
                }
                recovered = adaptive_printable_pieces(std::move(recovered), region_nozzles[orphan.region_id]);
                if (recovered.empty())
                    continue;

                std::vector<PlannedPatch> pieces;
                if (mode == Recovery::Split) {
                    PlannedPatch lower = donor;
                    lower.patch.top_idx       = split_top_idx;
                    lower.patch.merged_height = span_height(lower.patch.bottom_idx, split_top_idx);
                    lower.patch.set_area(recovered);
                    pieces.emplace_back(std::move(lower));
                }
                PlannedPatch column = donor;
                if (mode == Recovery::FromAbove)
                    column.patch.bottom_idx = orphan.bottom_idx;
                else {
                    if (mode == Recovery::Split) {
                        column.store_bottom_idx = split_top_idx + 1;
                        column.patch.bottom_idx = split_top_idx + 1;
                    }
                    column.patch.top_idx = orphan.top_idx;
                }
                column.patch.merged_height = span_height(column.patch.bottom_idx, column.patch.top_idx);
                column.patch.set_area(recovered);
                pieces.emplace_back(std::move(column));

                ExPolygons unchanged = diff_ex(donor.patch.area(), recovered);
                remaining = diff_ex(remaining, recovered);
                // Occupancy outside the run is unchanged; only the run is filled in.
                for (size_t idx = orphan.bottom_idx; idx <= orphan.top_idx; ++ idx)
                    occupy(idx, recovered);
                const AdaptiveMergePatch &taken = pieces.back().patch;
                if (mode == Recovery::Split)
                    BOOST_LOG_TRIVIAL(debug) << "[adaptive_merge] orphan region=" << orphan.region_id
                                             << " [" << orphan.bottom_idx << "," << orphan.top_idx << "]"
                                             << " " << orphan.source << " rebalanced from below, split=" << split_top_idx
                                             << " h=" << pieces.front().patch.merged_height << "+" << taken.merged_height;
                else
                    BOOST_LOG_TRIVIAL(debug) << "[adaptive_merge] orphan region=" << orphan.region_id
                                             << " [" << orphan.bottom_idx << "," << orphan.top_idx << "]"
                                             << " " << orphan.source
                                             << (mode == Recovery::FromAbove ? " absorbed from above into [" :
                                                                               " lifted from below into [")
                                             << taken.bottom_idx << "," << taken.top_idx << "] h=" << taken.merged_height
                                             << (taken.merged_height > orphan.range.max_height + EPSILON ?
                                                 " RELAXED_MAX" : "");
                // The donor itself is reused for the first piece, or keeps what the column left of it.
                // Do not use donor after appending: growing planned may invalidate the reference.
                size_t first_new = 0;
                if (unchanged.empty())
                    donor = std::move(pieces[first_new ++]);
                else
                    donor.patch.set_area(std::move(unchanged));
                for (size_t idx = first_new; idx < pieces.size(); ++ idx)
                    planned.emplace_back(std::move(pieces[idx]));
            }
            return remaining.empty();
        };

        if (! orphan.floating &&
            (recover(Recovery::FromAbove, orphan.range.max_height) ||
             recover(Recovery::FromBelow, orphan.range.max_height) ||
             recover(Recovery::Split, orphan.range.max_height) ||
             recover(Recovery::FromAbove, orphan.max_height) ||
             recover(Recovery::FromBelow, orphan.max_height)))
            continue;

        for (size_t idx = orphan.bottom_idx; idx <= orphan.top_idx; ++ idx) {
            AdaptiveMergePatch patch;
            patch.bottom_idx    = idx;
            patch.top_idx       = idx;
            patch.group_top     = true;
            patch.merged_height = layer_heights[idx];
            patch.set_area({});
            patch.set_suppressed_area(intersection_ex(
                remaining, m_layers[idx]->get_region(orphan.region_id)->raw_slices));
            m_layers[idx]->get_region(orphan.region_id)->adaptive_merge_patches.emplace_back(std::move(patch));
        }
        BOOST_LOG_TRIVIAL(debug) << "[adaptive_merge] orphan region=" << orphan.region_id
                                 << " [" << orphan.bottom_idx << "," << orphan.top_idx << "]"
                                 << " " << orphan.source << (orphan.floating ? " floating" : "") << " suppressed";
    }

    for (const PlannedPatch &planned_patch : planned) {
        // Orphan recovery may lower a patch after the initial partition. Build claims from the final span,
        // but only for patches whose source band and resolved floor are both truly anchored at layer 0.
        if (planned_patch.store_bottom_idx == 0 && planned_patch.patch.bottom_idx == 0 &&
            ! planned_patch.patch.area().empty())
            m_bed_slab_claims.push_back(
                { planned_patch.region_id, planned_patch.patch.top_idx, planned_patch.patch.area() });

        // Marker copies reach down to the band's planned floor as well as to the absorbed one: every step
        // the slab stands on is swallowed and must not fall back to a thin-layer toolpath.
        const size_t store_bottom = std::min(planned_patch.store_bottom_idx, planned_patch.patch.bottom_idx);
        for (size_t layer_idx = store_bottom; layer_idx <= planned_patch.patch.top_idx; ++ layer_idx) {
            AdaptiveMergePatch stored = planned_patch.patch;
            stored.group_top = layer_idx == planned_patch.patch.top_idx;
            m_layers[layer_idx]->get_region(planned_patch.region_id)
                ->adaptive_merge_patches.emplace_back(std::move(stored));
        }
    }

    this->apply_bed_slab_claims();
}

void PrintObject::apply_bed_slab_claims()
{
    // The layer-0 snapshot owns its XY footprint through its group top against fixed-grid regions. Merged
    // regions were already partitioned through patch.area(); trimming their source slices here would corrupt
    // the layer-0 contour from which their own first-band walls are generated.
    // What the slab takes from another region becomes the slab's own on that layer: its walls and fill are made from its
    // region's slices on the group top, so ground another colour owns by then would be printed by neither.
    const size_t region_count = this->num_printing_regions();
    for (const BedSlabClaim &claim : m_bed_slab_claims)
        for (size_t layer_idx = 0; layer_idx <= claim.top_idx; ++ layer_idx) {
            Polygons taken;
            for (size_t region_id = 0; region_id < region_count; ++ region_id) {
                if (region_id == claim.region_id)
                    continue;
                LayerRegion *region = m_layers[layer_idx]->get_region(region_id);
                if (layer_idx > 0 && ! region->slices.empty())
                    polygons_append(taken, intersection(to_expolygons(region->slices.surfaces), claim.area));
                if (! region->adaptive_merge_patches.empty())
                    continue;
                Surfaces kept;
                double   area_before = 0., area_after = 0.;
                for (const Surface &surface : region->slices.surfaces) {
                    area_before += surface.expolygon.area();
                    for (ExPolygon &expolygon : diff_ex(ExPolygons{ surface.expolygon }, claim.area)) {
                        area_after += expolygon.area();
                        kept.emplace_back(surface, std::move(expolygon));
                    }
                }
                region->slices.set(std::move(kept));
                // Review S6 (lead decision): Bambu's rule stays, the slab keeps the layer-0 outline and fills over a part
                // that starts inside it above the bed. make_perimeters() names the object; more than 0.01 mm2 counts.
                if (layer_idx > 0 && area_before - area_after > sqr(scaled<double>(0.1))) {
                    const unsigned int filament = unsigned(std::max(0, this->printing_region(region_id).config().wall_filament.value));
                    if (std::find(m_bed_slab_covered_filaments.begin(), m_bed_slab_covered_filaments.end(), filament) ==
                        m_bed_slab_covered_filaments.end())
                        m_bed_slab_covered_filaments.emplace_back(filament);
                }
            }
            if (std::abs(::Slic3r::area(taken)) > sqr(scaled<double>(0.1))) {
                LayerRegion *owner = m_layers[layer_idx]->get_region(claim.region_id);
                polygons_append(taken, to_polygons(owner->slices.surfaces));
                owner->slices.set(union_safety_offset_ex(taken), stInternal);
            }
        }
}

void AdaptiveMergePlanAccess::compute(PrintObject &object)
{
    object.compute_adaptive_merge_groups();
}

void PrintObject::_generate_support_material()
{
    if (is_tree(m_config.support_type.value)) {
        TreeSupport tree_support(*this, m_slicing_params);
        tree_support.throw_on_cancel = [this]() { this->throw_if_canceled(); };
        tree_support.generate();
    }
    else {
        PrintObjectSupportMaterial support_material(this, m_slicing_params);
        support_material.generate(*this);
    }
}

// BBS
#define SUPPORT_SURFACES_OFFSET_PARAMETERS jtSquare, 0.
#define SUPPORT_MATERIAL_MARGIN 1.2
template<typename PolysType>
void PrintObject::remove_bridges_from_contacts(
    const Layer* lower_layer,
    const Layer* current_layer,
    float extrusion_width,
    PolysType* overhang_regions,
    float max_bridge_length,
    bool break_bridge)
{
    // Extrusion width accounts for the roundings of the extrudates.
    // It is the maximum widh of the extrudate.
    float fw = extrusion_width;
    Lines overhang_perimeters = to_lines(*overhang_regions);
    auto layer_regions = current_layer->regions();
    Polygons lower_layer_polygons = to_polygons(lower_layer->lslices);
    const PrintObjectConfig& object_config = current_layer->object()->config();

    Polygons all_bridges;
    for (LayerRegion* layerm : layer_regions)
    {
        Polygons bridges;
        // Surface supporting this layer, expanded by 0.5 * nozzle_diameter, as we consider this kind of overhang to be sufficiently supported.
        Polygons lower_grown_slices = offset(lower_layer_polygons,
            //FIXME to mimic the decision in the perimeter generator, we should use half the external perimeter width.
            0.5f * fw, SUPPORT_SURFACES_OFFSET_PARAMETERS);
        Polylines overhang_perimeters = diff_pl(layerm->perimeters.as_polylines(), lower_grown_slices);
        // only consider straight overhangs
            // only consider overhangs having endpoints inside layer's slices
            // convert bridging polylines into polygons by inflating them with their thickness
            // since we're dealing with bridges, we can't assume width is larger than spacing,
            // so we take the largest value and also apply safety offset to be ensure no gaps
            // are left in between
        Flow bridge_flow = layerm->bridging_flow(frPerimeter, object_config.thick_bridges);
        float w = float(std::max(bridge_flow.scaled_width(), bridge_flow.scaled_spacing()));
        for (Polyline& polyline : overhang_perimeters)
            if (polyline.is_straight()) {
                // This is a bridge
                polyline.extend_start(fw);
                polyline.extend_end(fw);
                // Is the straight perimeter segment supported at both sides?
                Point pts[2] = { polyline.first_point(), polyline.last_point() };
                bool  supported[2] = { false, false };
                for (size_t i = 0; i < lower_layer->lslices.size() && !(supported[0] && supported[1]); ++i)
                    for (int j = 0; j < 2; ++j)
                        if (!supported[j] && lower_layer->lslices_bboxes[i].contains(pts[j]) && lower_layer->lslices[i].contains(pts[j]))
                            supported[j] = true;
                if (supported[0] && supported[1]) {
                    Polylines lines;
                    if (polyline.length() > max_bridge_length + 10) {
                        if (break_bridge) {
                            // equally divide the polyline
                            float len = polyline.length() / ceil(polyline.length() / max_bridge_length);
                            lines = polyline.equally_spaced_lines(len);
                            for (auto& line : lines) {
                                if (line.is_valid())
                                    line.clip_start(fw);
                                if (line.is_valid())
                                    line.clip_end(fw);
                            }
                        }
                    }
                    else
                        lines.push_back(polyline);
                    // Offset a polyline into a thick line.
                    polygons_append(bridges, offset(lines, 0.5f * w + 10.f));
                }
            }
        bridges = union_(bridges);

        // remove the entire bridges and only support the unsupported edges
        //FIXME the brided regions are already collected as layerm->bridged. Use it?
        for (const Surface& surface : layerm->fill_surfaces.surfaces)
            if (surface.surface_type == stBottomBridge && surface.bridge_angle != -1) {
                auto bbox      = get_extents(surface.expolygon);
                auto bbox_size = bbox.size();
                if (bbox_size[0] < max_bridge_length && bbox_size[1] < max_bridge_length)
                    polygons_append(bridges, surface.expolygon);
                else {
                    if (break_bridge) {
                        Polygons holes;
                        coord_t  x0 = bbox.min.x();
                        coord_t  x1 = bbox.max.x();
                        coord_t  y0 = bbox.min.y();
                        coord_t  y1 = bbox.max.y();
                        const int grid_lw = int(w/2); // grid line width

                        Vec2f bridge_direction{ cos(surface.bridge_angle),sin(surface.bridge_angle) };
                        if (fabs(bridge_direction(0)) > fabs(bridge_direction(1)))
                        {   // cut bridge along x-axis if bridge direction is aligned to x-axis more than to y-axis
                            // Note: surface.bridge_angle may be pi, so we can't compare it to 0 & pi/2.
                            int step = bbox_size(0) / ceil(bbox_size(0) / max_bridge_length);
                            for (int x = x0 + step; x < x1; x += step) {
                                Polygon poly;
                                poly.points = {Point(x - grid_lw, y0), Point(x + grid_lw, y0), Point(x + grid_lw, y1), Point(x - grid_lw, y1)};
                                holes.emplace_back(poly);
                            }
                        } else {
                            int step = bbox_size(1) / ceil(bbox_size(1) / max_bridge_length);
                            for (int y = y0 + step; y < y1; y += step) {
                                Polygon poly;
                                poly.points = {Point(x0, y - grid_lw), Point(x0, y + grid_lw), Point(x1, y + grid_lw), Point(x1, y - grid_lw)};
                                holes.emplace_back(poly);
                            }
                        }
                        auto expoly = diff_ex(surface.expolygon, holes);
                        polygons_append(bridges, expoly);
                    }
                }
            }
        //FIXME add the gap filled areas. Extrude the gaps with a bridge flow?
        // Remove the unsupported ends of the bridges from the bridged areas.
        //FIXME add supports at regular intervals to support long bridges!
        bridges = diff(bridges,
            // Offset unsupported edges into polygons.
            offset(layerm->unsupported_bridge_edges, scale_(SUPPORT_MATERIAL_MARGIN), SUPPORT_SURFACES_OFFSET_PARAMETERS));
        append(all_bridges, bridges);
    }
    if (typeid(overhang_regions) == typeid(ExPolygons*)) {
        *(ExPolygons*)overhang_regions = diff_ex(*overhang_regions, all_bridges, ApplySafetyOffset::Yes);
    }
    else if (typeid(overhang_regions) == typeid(Polygons*)) {
        *(Polygons*)overhang_regions = diff(*overhang_regions, all_bridges, ApplySafetyOffset::Yes);
    }
}

template void PrintObject::remove_bridges_from_contacts<ExPolygons>(
    const Layer* lower_layer,
    const Layer* current_layer,
    float extrusion_width,
    ExPolygons* overhang_regions,
    float max_bridge_length, bool break_bridge);
template void PrintObject::remove_bridges_from_contacts<Polygons>(
    const Layer* lower_layer,
    const Layer* current_layer,
    float extrusion_width,
    Polygons* overhang_regions,
    float max_bridge_length, bool break_bridge);


SupportNecessaryType PrintObject::is_support_necessary()
{
    const double cantilevel_dist_thresh = scale_(6);

    TreeSupport tree_support(*this, m_slicing_params);
    tree_support.support_type = SupportType::stTreeAuto; // need to set support type to fully utilize the power of feature detection
    tree_support.detect_overhangs(true);
    this->clear_support_layers();
    if (tree_support.has_sharp_tails)
        return SharpTail;
    else if (tree_support.has_cantilever && tree_support.max_cantilever_dist > cantilevel_dist_thresh)
        return Cantilever;

    return NoNeedSupp;
}

static void project_triangles_to_slabs(ConstLayerPtrsAdaptor layers, const indexed_triangle_set &custom_facets, const Transform3f &tr, bool seam, std::vector<Polygons> &out)
{
    if (custom_facets.indices.empty())
        return;

    const float tr_det_sign = (tr.matrix().determinant() > 0. ? 1.f : -1.f);

    // The projection will be at most a pentagon. Let's minimize heap
    // reallocations by saving in in the following struct.
    // Points are used so that scaling can be done in parallel
    // and they can be moved from to create an ExPolygon later.
    struct LightPolygon {
        LightPolygon() { pts.reserve(5); }
        LightPolygon(const std::array<Vec2f, 3>& tri) {
            pts.reserve(3);
            pts.emplace_back(scaled<coord_t>(tri.front()));
            pts.emplace_back(scaled<coord_t>(tri[1]));
            pts.emplace_back(scaled<coord_t>(tri.back()));
        }

        Points pts;

        void add(const Vec2f& pt) {
            pts.emplace_back(scaled<coord_t>(pt));
            assert(pts.size() <= 5);
        }
    };

    // Structure to collect projected polygons. One element for each triangle.
    // Saves vector of polygons and layer_id of the first one.
    struct TriangleProjections {
        size_t first_layer_id;
        std::vector<LightPolygon> polygons;
    };

    // Vector to collect resulting projections from each triangle.
    std::vector<TriangleProjections> projections_of_triangles(custom_facets.indices.size());

    // Iterate over all triangles.
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0, custom_facets.indices.size()),
        [&custom_facets, &tr, tr_det_sign, seam, layers, &projections_of_triangles](const tbb::blocked_range<size_t>& range) {
        for (size_t idx = range.begin(); idx < range.end(); ++ idx) {

        std::array<Vec3f, 3> facet;

        // Transform the triangle into worlds coords.
        for (int i=0; i<3; ++i)
            facet[i] = tr * custom_facets.vertices[custom_facets.indices[idx](i)];

        // Ignore triangles with upward-pointing normal. Don't forget about mirroring.
        float z_comp = (facet[1]-facet[0]).cross(facet[2]-facet[0]).z();
        if (! seam && tr_det_sign * z_comp > 0.)
            continue;

        // The algorithm does not process vertical triangles, but it should for seam.
        // In that case, tilt the triangle a bit so the projection does not degenerate.
        if (seam && z_comp == 0.f)
            facet[0].x() += float(EPSILON);

        // Sort the three vertices according to z-coordinate.
        std::sort(facet.begin(), facet.end(),
                  [](const Vec3f& pt1, const Vec3f&pt2) {
                      return pt1.z() < pt2.z();
                  });

        std::array<Vec2f, 3> trianglef;
        for (int i=0; i<3; ++i)
            trianglef[i] = to_2d(facet[i]);

        // Find lowest slice not below the triangle.
        auto it = std::lower_bound(layers.begin(), layers.end(), facet[0].z()+EPSILON,
                      [](const Layer* l1, float z) {
                           return l1->slice_z < z;
                      });

        // Count how many projections will be generated for this triangle
        // and allocate respective amount in projections_of_triangles.
        size_t first_layer_id = projections_of_triangles[idx].first_layer_id = it - layers.begin();
        size_t last_layer_id  = first_layer_id;
        // The cast in the condition below is important. The comparison must
        // be an exact opposite of the one lower in the code where
        // the polygons are appended. And that one is on floats.
        while (last_layer_id + 1 < layers.size()
            && float(layers[last_layer_id]->slice_z) <= facet[2].z())
            ++last_layer_id;

        if (first_layer_id == last_layer_id) {
            // The triangle fits just a single slab, just project it. This also avoids division by zero for horizontal triangles.
            float dz = facet[2].z() - facet[0].z();
            assert(dz >= 0);
            // The face is nearly horizontal and it crosses the slicing plane at first_layer_id - 1.
            // Rather add this face to both the planes.
            bool add_below = dz < float(2. * EPSILON) && first_layer_id > 0 && layers[first_layer_id - 1]->slice_z > facet[0].z() - EPSILON;
            projections_of_triangles[idx].polygons.reserve(add_below ? 2 : 1);
            projections_of_triangles[idx].polygons.emplace_back(trianglef);
            if (add_below) {
                -- projections_of_triangles[idx].first_layer_id;
                projections_of_triangles[idx].polygons.emplace_back(trianglef);
            }
            continue;
        }

        projections_of_triangles[idx].polygons.resize(last_layer_id - first_layer_id + 1);

        // Calculate how to move points on triangle sides per unit z increment.
        Vec2f ta(trianglef[1] - trianglef[0]);
        Vec2f tb(trianglef[2] - trianglef[0]);
        ta *= 1.f/(facet[1].z() - facet[0].z());
        tb *= 1.f/(facet[2].z() - facet[0].z());

        // Projection on current slice will be built directly in place.
        LightPolygon* proj = &projections_of_triangles[idx].polygons[0];
        proj->add(trianglef[0]);

        bool passed_first = false;
        bool stop = false;

        // Project a sub-polygon on all slices intersecting the triangle.
        while (it != layers.end()) {
            const float z = float((*it)->slice_z);

            // Projections of triangle sides intersections with slices.
            // a moves along one side, b tracks the other.
            Vec2f a;
            Vec2f b;

            // If the middle vertex was already passed, append the vertex
            // and use ta for tracking the remaining side.
            if (z > facet[1].z() && ! passed_first) {
                proj->add(trianglef[1]);
                ta = trianglef[2]-trianglef[1];
                ta *= 1.f/(facet[2].z() - facet[1].z());
                passed_first = true;
            }

            // This slice is above the triangle already.
            if (z > facet[2].z() || it+1 == layers.end()) {
                proj->add(trianglef[2]);
                stop = true;
            }
            else {
                // Move a, b along the side it currently tracks to get
                // projected intersection with current slice.
                a = passed_first ? (trianglef[1]+ta*(z-facet[1].z()))
                                 : (trianglef[0]+ta*(z-facet[0].z()));
                b = trianglef[0]+tb*(z-facet[0].z());
                proj->add(a);
                proj->add(b);
            }

           if (stop)
                break;

            // Advance to the next layer.
            ++it;
            ++proj;
            assert(proj <= &projections_of_triangles[idx].polygons.back() );

            // a, b are first two points of the polygon for the next layer.
            proj->add(b);
            proj->add(a);
        }
    }
    }); // end of parallel_for

    // Make sure that the output vector can be used.
    out.resize(layers.size());

    // Now append the collected polygons to respective layers.
    for (auto& trg : projections_of_triangles) {
        int layer_id = int(trg.first_layer_id);
        for (LightPolygon &poly : trg.polygons) {
            if (layer_id >= int(out.size()))
                break; // part of triangle could be projected above top layer
            assert(! poly.pts.empty());
            // The resulting triangles are fed to the Clipper library, which seem to handle flipped triangles well.
//                if (cross2(Vec2d((poly.pts[1] - poly.pts[0]).cast<double>()), Vec2d((poly.pts[2] - poly.pts[1]).cast<double>())) < 0)
//                    std::swap(poly.pts.front(), poly.pts.back());

            out[layer_id].emplace_back(std::move(poly.pts));
            ++layer_id;
        }
    }
}

void PrintObject::project_and_append_custom_facets(
        bool seam, EnforcerBlockerType type, std::vector<Polygons>& out, std::vector<std::pair<Vec3f, Vec3f>>* vertical_points) const
{
    for (const ModelVolume* mv : this->model_object()->volumes)
        if (mv->is_model_part()) {
            const indexed_triangle_set custom_facets = seam
                    ? mv->seam_facets.get_facets_strict(*mv, type)
                    : mv->supported_facets.get_facets_strict(*mv, type);
            if (! custom_facets.indices.empty()) {
                if (seam)
                    project_triangles_to_slabs(this->layers(), custom_facets,
                        (this->trafo_centered() * mv->get_matrix()).cast<float>(),
                        seam, out);
                else {
                    std::vector<Polygons> projected;
                    // Support blockers or enforcers. Project downward facing painted areas upwards to their respective slicing plane.
                    slice_mesh_slabs(custom_facets, zs_from_layers(this->layers()), this->trafo_centered() * mv->get_matrix(), nullptr, &projected, vertical_points, [](){});
                    // Merge these projections with the output, layer by layer.
                    assert(! projected.empty());
                    assert(out.empty() || out.size() == projected.size());
                    if (out.empty())
                        out = std::move(projected);
                    else
                        for (size_t i = 0; i < out.size(); ++ i)
                            append(out[i], std::move(projected[i]));
                }
            }
        }
}

const Layer* PrintObject::get_layer_at_printz(coordf_t print_z) const {
    auto it = Slic3r::lower_bound_by_predicate(m_layers.begin(), m_layers.end(), [print_z](const Layer *layer) { return layer->print_z < print_z; });
    return (it == m_layers.end() || (*it)->print_z != print_z) ? nullptr : *it;
}



Layer* PrintObject::get_layer_at_printz(coordf_t print_z) { return const_cast<Layer*>(std::as_const(*this).get_layer_at_printz(print_z)); }



// Get a layer approximately at print_z.
const Layer* PrintObject::get_layer_at_printz(coordf_t print_z, coordf_t epsilon) const {
    coordf_t limit = print_z - epsilon;
    auto it = Slic3r::lower_bound_by_predicate(m_layers.begin(), m_layers.end(), [limit](const Layer *layer) { return layer->print_z < limit; });
    return (it == m_layers.end() || (*it)->print_z > print_z + epsilon) ? nullptr : *it;
}



Layer* PrintObject::get_layer_at_printz(coordf_t print_z, coordf_t epsilon) { return const_cast<Layer*>(std::as_const(*this).get_layer_at_printz(print_z, epsilon)); }

const Layer *PrintObject::get_first_layer_bellow_printz(coordf_t print_z, coordf_t epsilon) const
{
    coordf_t limit = print_z + epsilon;
    auto it = Slic3r::lower_bound_by_predicate(m_layers.begin(), m_layers.end(), [limit](const Layer *layer) { return layer->print_z < limit; });
    return (it == m_layers.begin()) ? nullptr : *(--it);
}
int PrintObject::get_layer_idx_get_printz(coordf_t print_z, coordf_t epsilon) {
    coordf_t limit = print_z + epsilon;
    auto     it    = Slic3r::lower_bound_by_predicate(m_layers.begin(), m_layers.end(), [limit](const Layer *layer) { return layer->print_z < limit; });
    return (it == m_layers.begin()) ? -1 : std::distance(m_layers.begin(), it);
}
// BBS
const Layer* PrintObject::get_layer_at_bottomz(coordf_t bottom_z, coordf_t epsilon) const {
    coordf_t limit_upper = bottom_z + epsilon;
    coordf_t limit_lower = bottom_z - epsilon;

    for (const Layer* layer : m_layers) {
        if (layer->bottom_z() > limit_lower)
            return layer->bottom_z() < limit_upper ? layer : nullptr;
    }

    return nullptr;
}

Layer* PrintObject::get_layer_at_bottomz(coordf_t bottom_z, coordf_t epsilon) { return const_cast<Layer*>(std::as_const(*this).get_layer_at_bottomz(bottom_z, epsilon)); }


} // namespace Slic3r
