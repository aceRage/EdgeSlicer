#ifndef slic3r_FillBase_hpp_
#define slic3r_FillBase_hpp_

#include <assert.h>
#include <memory.h>
#include <float.h>
#include <stdint.h>
#include <stdexcept>

#include <type_traits>

#include "../libslic3r.h"
#include "../BoundingBox.hpp"
#include "../Exception.hpp"
#include "../Utils.hpp"
#include "../ExPolygon.hpp"
//BBS: necessary header for new function
#include "../PrintConfig.hpp"
#include "../Flow.hpp"
#include "../ExtrusionEntity.hpp"
#include "FillCornerSmoothing.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../ShortestPath.hpp"

namespace Slic3r {

class Surface;
class AdaptiveInfillField;
enum InfillPattern : int;

namespace FillAdaptive {
    struct Octree;
};

// Infill shall never fail, therefore the error is classified as RuntimeError, not SlicingError.
class InfillFailedException : public Slic3r::RuntimeError {
public:
    InfillFailedException() : Slic3r::RuntimeError("Infill failed") {}
};

struct LockRegionParam
{
    LockRegionParam() {}
    std::map<float, ExPolygons> skin_density_params;
    std::map<float, ExPolygons> skeleton_density_params;
    std::map<Flow, ExPolygons>  skin_flow_params;
    std::map<Flow, ExPolygons>  skeleton_flow_params;
    // Phase 2b (contour-hugging skin), from BambuStudio's LockRegionParam - both trees AGPL-3.0,
    // re-implemented against this tree's shapes. `outlook` holds the non-stInternal fill surfaces
    // of the layer (the model's own top/bottom skin), collected by Layer::set_outlook_range() when
    // infill_instead_top_bottom_surfaces is on; those areas become skin regardless of depth, so the
    // skin band follows the contour instead of sitting in a uniform offset band. Empty (the
    // default) makes get_skin_and_skeleton_area() fall back to the plain depth offset, which is
    // exactly the pre-feature split.
    ExPolygons                  outlook;
    // Per-region skin/lock depths, in scaled coordinates. Two regions on one layer can carry
    // different depths; keying the areas by depth keeps them apart the way the density and flow
    // maps already do.
    std::map<float, ExPolygons> skin_depths_params;
    std::map<float, ExPolygons> locked_depths_params;
};

struct FillParams
{
    bool        full_infill() const { return density > 0.9999f; }
    // Don't connect the fill lines around the inner perimeter.
    bool        dont_connect() const { return anchor_length_max < 0.05f; }

    // Fill density, fraction in <0, 1>
    float       density 		{ 0.f };
    int   multiline{1};
    InfillStrategy infill_strategy { InfillStrategy::Default };
    bool        non_crossing() const { return is_non_crossing_strategy(infill_strategy, multiline); }

    // Length of an infill anchor along the perimeter.
    // 1000mm is roughly the maximum length line that fits into a 32bit coord_t.
    float       anchor_length       { 1000.f };
    float       anchor_length_max   { 1000.f };

    // G-code resolution.
    double      resolution          { 0.0125 };

    // Don't adjust spacing to fill the space evenly.
    bool        dont_adjust 	{ true };

    // Monotonic infill - strictly left to right for better surface quality of top infills.
    bool 		monotonic		{ false };

    // For Honeycomb.
    // we were requested to complete each loop;
    // in this case we don't try to make more continuous paths
    bool        complete 		{ false };

    // For Concentric infill, to switch between Classic and Arachne.
    bool        use_arachne{ false };
    // Layer height for Concentric infill with Arachne.
    coordf_t    layer_height    { 0.f };

    // For Gyroid: when true, use the parameterized "optimized" variant.
    bool        gyroid_optimized { false };

    // For TPMS: grade the density from the surface to the interior of the object. Density fraction.
    AdaptiveInfillMode     adaptive_infill_mode { AdaptiveInfillMode::Disabled };
    float                adaptive_infill_interior_density { 0.f };
    AdaptiveInfillGradient adaptive_infill_gradient { AdaptiveInfillGradient::Linear };

    // Orca: corner smoothing factor in the range [0, 1].
    double      smooth_factor { 0. };
    // The corner smoothing in scaled coordinates.
    CornerSmoothing corner_smoothing() const { return CornerSmoothing{smooth_factor, scaled<double>(corner_smoothing_tolerance(resolution))}; }

    // For Lateral lattice
    coordf_t    lateral_lattice_angle_1    { 0.f };
    coordf_t    lateral_lattice_angle_2    { 0.f };
    InfillPattern pattern{ ipRectilinear };

    // For Lateral Honeycomb
    float       infill_overhang_angle    { 60 };

    // BBS
    Flow            flow;
    ExtrusionRole   extrusion_role{ ExtrusionRole(0) };
    bool            using_internal_flow{ false };
    //BBS: only used for new top surface pattern
    float           no_extrusion_overlap{ 0.0 };
    const           PrintRegionConfig* config{ nullptr };
    bool            dont_sort{ false }; // do not sort the lines, just simply connect them
    bool            can_reverse{true};

    // Orca: forced print order of surface fill loops/fragments for center-based patterns
    // (Concentric, Spiral Inset, Archimedean Chords, Octagram Spiral). Default keeps shortest-path ordering.
    SurfaceFillOrder fill_order { SurfaceFillOrder::Default };
    // Orca: fill with lines in a single sweep across the holes.
    bool            global_fill{ false };
    // Orca: slices of the layer below, for the bridge patterns that depend on where a bridge is held.
    const ExPolygons *lower_slices{ nullptr };

    float           horiz_move{0.0}; //move infill to get cross zag pattern
    bool            symmetric_infill_y_axis{false};
    bool            infill_complete_top{false};
    coord_t         symmetric_y_axis{0};
    bool            locked_zag{false};
    float           infill_lock_depth{0.0};
    float           skin_infill_depth{0.0};
    CenterOfSurfacePattern center_of_surface_pattern{CenterOfSurfacePattern::Each_Surface};
};
static_assert(IsTriviallyCopyable<FillParams>::value, "FillParams class is not POD (and it should be - see constructor).");

class Fill
{
public:
    // Index of the layer.
    size_t      layer_id;
    // Z coordinate of the top print surface, in unscaled coordinates
    coordf_t    z;
    // in unscaled coordinates
    coordf_t    spacing;
    // infill / perimeter overlap, in unscaled coordinates
    coordf_t    overlap;
    // in radians, ccw, 0 = East
    float       angle;
    // Orca: is_using_template_angle
    bool        is_using_template_angle{false};
    // In scaled coordinates. Maximum lenght of a perimeter segment connecting two infill lines.
    // Used by the FillRectilinear2, FillGrid2, FillTriangles, FillStars and FillCubic.
    // If left to zero, the links will not be limited.
    coord_t     link_max_length;
    // In scaled coordinates. Used by the concentric infill pattern to clip the loops to create extrusion paths.
    coord_t     loop_clipping;
    // In scaled coordinates. Bounding box of the 2D projection of the object.
    BoundingBox bounding_box;
    // EdgeSlicer: set by Layer::make_fills() when bounding_box is a separated-infill body's box (Orca #16274), so
    // the origin-aligned patterns are moved onto it. Upstream moves them onto the box centre whenever there is a
    // box, relying on the object box being centred on the origin; other callers here (stabilizers) pass boxes
    // that are not, and must keep their patterns where they were.
    bool        align_to_box_center { false };

    // Octree builds on mesh for usage in the adaptive cubic infill
    FillAdaptive::Octree* adapt_fill_octree = nullptr;

    // Radial coordinate inside the object for the adaptive TPMS infill
    const AdaptiveInfillField* adaptive_infill_field = nullptr;

    // PrintConfig and PrintObjectConfig are used by infills that use Arachne (Concentric and FillEnsuring).
    // Orca: also used by gap fill function.
    const PrintConfig       *print_config        = nullptr;
    const PrintObjectConfig *print_object_config = nullptr;

    // BBS: all no overlap expolygons in same layer
    ExPolygons  no_overlap_expolygons;

    static float infill_anchor;
    static float infill_anchor_max;

public:
    virtual ~Fill() {}
    virtual Fill* clone() const = 0;

    static Fill* new_from_type(const InfillPattern type);
    static Fill* new_from_type(const std::string &type);
    static bool  use_bridge_flow(const InfillPattern type);

    void         set_bounding_box(const Slic3r::BoundingBox &bbox) { bounding_box = bbox; }
    BoundingBox  extended_object_bounding_box() const;
    // Use bridge flow for the fill?
    virtual bool use_bridge_flow() const { return false; }

    // Do not sort the fill lines to optimize the print head path?
    virtual bool no_sort() const { return false; }

    // ZAA: keep the fill direction constant on contoured tops, for a consistent surface pattern.
    bool dont_alternate_fill_direction = false;

    virtual bool is_self_crossing() = 0;

    // Return true if infill has a consistent pattern between layers.
    virtual bool has_consistent_pattern() const { return false; }

    // Orca: Is the pattern laid out from the origin instead of the bounding box center?
    virtual bool aligned_to_origin() const { return false; }

    // Perform the fill.
    virtual Polylines fill_surface(const Surface *surface, const FillParams &params);
    virtual ThickPolylines fill_surface_arachne(const Surface* surface, const FillParams& params);
    virtual void set_lock_region_param(const LockRegionParam &lock_param){};
    // Locked Zag: the pattern each band is drawn with. Only FillLockedZag overrides it.
    virtual void set_skin_and_skeleton_pattern(const InfillPattern &skin_pattern, const InfillPattern &skeleton_pattern){};
    // Hand a freshly built sub-filler everything Layer::make_fills() set up on this one, so the
    // skin/skeleton sub-patterns are positioned, angled and clipped exactly like the Locked Zag
    // filler they stand in for. Deliberately NOT adapt_fill_octree / the lightning generator:
    // those are null when the region's sparse pattern is lockedzag, which is why the patterns
    // needing them are excluded from locked_sk*_infill_pattern's enum (see PrintConfig.cpp).
    virtual void copy_fill_data(const Fill *f) {
        layer_id                     = f->layer_id;
        z                            = f->z;
        spacing                      = f->spacing;
        overlap                      = f->overlap;
        angle                        = f->angle;
        is_using_template_angle      = f->is_using_template_angle;
        dont_alternate_fill_direction = f->dont_alternate_fill_direction;
        link_max_length              = f->link_max_length;
        loop_clipping                = f->loop_clipping;
        bounding_box                 = f->bounding_box;
        align_to_box_center          = f->align_to_box_center;
        print_config                 = f->print_config;
        print_object_config          = f->print_object_config;
        no_overlap_expolygons        = f->no_overlap_expolygons;
    }
    // BBS: this method is used to fill the ExtrusionEntityCollection.
    // It call fill_surface by default
    virtual void fill_surface_extrusion(const Surface *surface, const FillParams &params, ExtrusionEntitiesPtr &out);

protected:
    Fill() :
        layer_id(size_t(-1)),
        z(0.),
        spacing(0.),
        // Infill / perimeter overlap.
        overlap(0.),
        // Initial angle is undefined.
        angle(FLT_MAX),
        link_max_length(0),
        loop_clipping(0),
        // The initial bounding box is empty, therefore undefined.
        bounding_box(Point(0, 0), Point(-1, -1))
        {}

    // The expolygon may be modified by the method to avoid a copy.
    virtual void    _fill_surface_single(
        const FillParams                & /* params */,
        unsigned int                      /* thickness_layers */,
        const std::pair<float, Point>   & /* direction */,
        ExPolygon                         /* expolygon */,
        Polylines                       & /* polylines_out */) {}

    // Used for concentric infill to generate ThickPolylines using Arachne.
    virtual void _fill_surface_single(const FillParams& params,
        unsigned int                   thickness_layers,
        const std::pair<float, Point>& direction,
        ExPolygon                      expolygon,
        ThickPolylines& thick_polylines_out) {}

    virtual float _layer_angle(size_t idx) const { return is_using_template_angle ? 0.f : (idx & 1) ? float(M_PI/2.) : 0.f; }

    virtual std::pair<float, Point> _infill_direction(const Surface *surface) const;
    
    // Orca: Dedicated function to calculate gap fill lines for the provided surface, according to the print object parameters
    // and append them to the out ExtrusionEntityCollection.
    void _create_gap_fill(const Surface* surface, const FillParams& params, ExtrusionEntityCollection* out);

public:
    static void connect_infill(Polylines &&infill_ordered, const ExPolygon &boundary, Polylines &polylines_out, const double spacing, const FillParams &params);
    static void connect_infill(Polylines &&infill_ordered, const Polygons &boundary, const BoundingBox& bbox, Polylines &polylines_out, const double spacing, const FillParams &params);
    static void connect_infill(Polylines &&infill_ordered, const std::vector<const Polygon*> &boundary, const BoundingBox &bbox, Polylines &polylines_out, double spacing, const FillParams &params);

    static void chain_or_connect_infill(Polylines &&infill_ordered, const ExPolygon &boundary, Polylines &polylines_out, const double spacing, const FillParams &params);

    static void connect_base_support(Polylines &&infill_ordered, const std::vector<const Polygon*> &boundary_src, const BoundingBox &bbox, Polylines &polylines_out, const double spacing, const FillParams &params);
    static void connect_base_support(Polylines &&infill_ordered, const Polygons &boundary_src, const BoundingBox &bbox, Polylines &polylines_out, const double spacing, const FillParams &params);

    static coord_t  _adjust_solid_spacing(const coord_t width, const coord_t distance);
};
   //Fill  Multiline 
   void multiline_fill(Polylines& polylines, const FillParams& params, float spacing);
   // Joins polylines whose ends are at most max_gap apart, shortest gaps first and without closing a loop, so each such
   // group prints as one path. Without can_reverse only the end of one polyline joins the start of another.
   void join_close_ends(Polylines &polylines, double max_gap, bool can_reverse);
   // Orca: the outlines of the non-crossing sparse infill paths. Upstream's multiline_fill() of #11435: each centerline
   // becomes params.multiline lines spacing apart, the center line itself for an odd count and closed outlines around
   // it. EdgeSlicer keeps its own multiline_fill() (parallel copies) for every other pattern, so this is separate.
   void multiline_outlines(Polylines &polylines, const FillParams &params, float spacing);
   // Orca: clipping also cuts a closed outline of multiline_outlines() at its first point, anywhere along a line.
   // Joins those pieces back.
   void join_cut_outlines(Polylines &polylines, const FillParams &params);
   // EdgeSlicer: intersection_pl() of paths that may be closed rings, each ring rejoined where clipping cut it at its first point.
   Polylines intersection_pl_rejoining_rings(const Polylines &polylines, const ExPolygons &clip);
// Orca: appends the gap fills of a fill whose extrusions keep their order, each where it adds the least travel.
void insert_gap_fill(const ThickPolylines &gaps, const Flow &flow, ExtrusionEntitiesPtr &entities);
} // namespace Slic3r

#endif // slic3r_FillBase_hpp_
