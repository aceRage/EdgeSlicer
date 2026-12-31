#ifndef slic3r_AdaptiveLayerMerge_hpp_
#define slic3r_AdaptiveLayerMerge_hpp_

// Mixed-layer-height band planner, ported from BambuStudio v02.09.01.70 src/libslic3r/AdaptiveLayerMerge.{hpp,cpp}
// (AGPL-3.0). Pure planning functions plus the patch record a planned band is stored as. Since step 3 the planner
// runs from PrintObject::make_perimeters() on plates whose used filaments print through more than one nozzle
// diameter; Layer::make_perimeters() and PrintObject::combine_adaptive_infill() consume the patches. Since step 4
// the supports follow the same ladders (Support/SupportMergePlan.cpp). The Bambu 3MF keys (step 5) still ignore them.

#include "ExPolygon.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace Slic3r {

class Layer;
class Model;
class DynamicPrintConfig;
class PrintConfig;
class PrintObject;

struct AdaptiveLayerHeightRange
{
    double min_height { 0. };
    double max_height { 0. };

    bool contains(double height) const;
};

// One planned merge: a region extrudes `area()` once, on layer `top_idx`, at `merged_height`, and extrudes
// nothing on the layers below it in the span.
struct AdaptiveMergePatch
{
    // A region may carry multiple disjoint patches on one group-top layer. They keep the nozzle's common
    // top_idx but may start at different bottom_idx values after local Z-conflict clipping.
    size_t     bottom_idx { 0 };
    size_t     top_idx { 0 };
    // Only set on the copy owned by the group-top LayerRegion. Layer::id() may be offset against the
    // PrintObject layer index (raft layers, bottom layers dropped by fix_slicing_errors), so the role
    // has to be stored explicitly instead of being derived from top_idx.
    bool       group_top { false };
    double     merged_height { 0. };

    // The retained contour is extruded on the group top and marks the swallowed footprint on lower layers.
    const ExPolygons &area() const
    {
        static const ExPolygons empty;
        return m_area ? *m_area : empty;
    }

    void set_area(ExPolygons area) { m_area = std::make_shared<const ExPolygons>(std::move(area)); }

    // Geometry that could not be assigned to a printable slab. It is intentionally separate from area():
    // the patch must suppress fill in this footprint without generating walls or claiming Z occupancy.
    const ExPolygons &suppressed_area() const
    {
        static const ExPolygons empty;
        return m_suppressed_area ? *m_suppressed_area : empty;
    }

    void set_suppressed_area(ExPolygons area)
    {
        m_suppressed_area = std::make_shared<const ExPolygons>(std::move(area));
    }

    bool has_suppressed_area() const { return bool(m_suppressed_area); }

private:
    // All copies stored across a merge span share the same immutable geometry.
    std::shared_ptr<const ExPolygons> m_area;
    std::shared_ptr<const ExPolygons> m_suppressed_area;
};

// One band of the layer stack, [bottom_idx, top_idx] inclusive. A nozzle prints the band as a single
// extrusion of merged_height, placed on the top layer; the layers below it are dropped.
struct AdaptiveLayerBand
{
    // Ordinary bands are shaped by top_idx. The first band is special: callers use the true first-layer
    // contour and color, and top_idx only selects the physical Z where that snapshot is extruded.
    size_t bottom_idx { 0 };
    size_t top_idx { 0 };
    double merged_height { 0. };
};

AdaptiveLayerHeightRange adaptive_layer_height_range(double nozzle_diameter);

// Top gap between support and the object above it for a nozzle diameter. Only 0.2 / 0.4 / 0.6 / 0.8 ship;
// anything else takes the nearest one.
float support_top_z_for_nozzle(double nozzle_diameter);

// Keep only the pieces a nozzle of this diameter could really lay a bead into. Two contours polygonised
// apart - consecutive slices of a shrinking shape, a slice and the paint covering it - never coincide point
// for point, and what one has over the other is a fringe of degenerate, near zero area slivers. Offsetting a
// degenerate contour makes Clipper hand back islands orders of magnitude larger than what it was given, so
// the area test comes first and the erosion is read as a yes/no answer only: the returned pieces are always
// the originals, never the output of the offset.
ExPolygons adaptive_printable_pieces(ExPolygons pieces, double nozzle_diameter);

// Like adaptive_printable_pieces(), but also trims every kept piece down to the part a bead of this nozzle
// fits into. A sloped wall's fringe that widens at one corner passes the yes/no test as a whole, and its
// hairline tails would otherwise become a patch of their own and be walled as fragmented thin lines.
ExPolygons adaptive_printable_core(ExPolygons pieces, double nozzle_diameter);

// The footprint of a layer whose orphans were suppressed: sliced, but extruded by no region. What rests on it
// is not supported there.
ExPolygons adaptive_suppressed_orphan_area(const Layer &layer);

// Id convention (kept deliberately, documented rather than unified): the vector-taking gates below
// (has_multiple_used_nozzle_diameters, adaptive_band_reference_nozzle) take 0-based filament indices, as Bambu's
// API and Print::extruders() do. adaptive_layer_height_range_for_filament takes a 1-based filament id, because it
// forwards straight into Edge's nozzle_diameter_for_filament / physical_extruder_for_filament, which are 1-based
// across Edge. Unifying would mean changing either Bambu's ported API or Edge-wide helpers, so it is left as is.
//
// True when the filaments handed in do not all share one nozzle diameter. filament_ids are 0 based; pass the
// filaments the print actually uses. Diameters are resolved through Edge's nozzle_diameter_for_filament(), which
// honors filament_nozzle_assignment (per-nozzle P2), nozzle_diameter_override (P7) and rack slots (P4/P9), so the
// gate cannot disagree with the flows behind it.
bool has_multiple_used_nozzle_diameters(const PrintConfig &print_config, const std::vector<unsigned int> &filament_ids);

// How many base layers one nozzle merges into a single extrusion. The stack is sliced at the user's
// layer_height; min_nozzle_diameter is only the ratio's denominator (how many of those base layers a
// bigger nozzle covers per extrusion), not a grid. A 0.8 nozzle next to a 0.2 reference keeps one
// contour out of every four at equal layer_height. The ratio is corrected when the resulting thickness
// falls outside what the nozzle can actually extrude. Returns 1 when the nozzle has to print every
// layer on its own.
size_t adaptive_layer_band_size(double nozzle_diameter, double min_nozzle_diameter, double base_layer_height);
// The same, walked into `range` instead of the plain diameter window: the live planner passes the per-nozzle clamp
// (adaptive_layer_height_range_for_nozzle) so a band never exceeds the configured min/max layer height of its nozzle.
size_t adaptive_layer_band_size(double nozzle_diameter, double min_nozzle_diameter, double base_layer_height,
                                const AdaptiveLayerHeightRange &range);

// Split the complete layer stack into bands of band_size layers. The first band starts at the object base
// and is extruded on its top layer with the complete merged height, so it rests on the bed or on the
// object's raft/support substrate. Every nozzle shares that anchor, so bands of commensurate sizes nest
// into each other and their boundaries never straddle.
//
// band_tops optionally marks hard structural boundaries that a band must not straddle. Colour ownership
// changes are deliberately not such boundaries: every nozzle keeps its fixed ladder and the caller aligns
// ownership to the band's anchor contour. The marks are honored unless doing so would leave a segment the
// nozzle cannot extrude, in which case printability wins. Pass an empty vector for the normal fixed grid.
//
// Unlike a fixed stride, no layer is left out: a tail too short for a full band is folded back into the
// segment before it and the segment is re-cut from the base anchor, so eight layers with band_size five come out
// as 5 + 3 (a full band from the base, then the short tail as its own band; Bambu's upstream comment says 4 + 4,
// which the code does not do). Returns an empty plan when band_size is 1, i.e. when this nozzle merges nothing.
std::vector<AdaptiveLayerBand> build_adaptive_layer_bands(
    const std::vector<double>      &layer_heights,
    size_t                          band_size,
    const AdaptiveLayerHeightRange &height_range,
    const std::vector<uint8_t>     &band_tops = {});

// Owner go 2026-12-02 (mixed first slab): the top layer of the bed slab a nozzle prints when the first layer is too thin
// for it (layer_heights[0] below range.min_height): the whole number of layers from the bed whose total is nearest half
// the nozzle diameter, inside `range` (a tie takes the thinner slab). 0 when the first layer is printable as it is, or
// when no such total exists. Callers pass the nozzle's own range (adaptive_layer_height_range()), not a ladder window.
size_t adaptive_first_slab_top(const std::vector<double> &layer_heights, double nozzle_diameter, const AdaptiveLayerHeightRange &range);

// Edge: one nozzle's fixed ladder over a whole object layer stack, the way the live planner builds it. Layer 0 prints
// as sliced and the bands are cut from layer 1 up, unless `first_slab_top` > 0: then the first band is the bed slab
// [0, first_slab_top] (adaptive_first_slab_top()) and the ladder continues above it. Indices refer to the full stack.
// `ladder_slab_top` (review S4) is the nozzle's own slab top when this stack's first band is shorter (a part with a
// shorter run from the bed) or absent (a region off the bed): the ladder then still starts above the nozzle's slab, so
// one nozzle keeps one ladder. compute_adaptive_merge_groups() and the support merge plan both go through this, which
// is what keeps a support slab on a band top the walls of the same nozzle use.
std::vector<AdaptiveLayerBand> build_adaptive_layer_ladder(
    const std::vector<double>      &layer_heights,
    size_t                          band_size,
    const AdaptiveLayerHeightRange &height_range,
    const std::vector<uint8_t>     &band_tops = {},
    size_t                          first_slab_top = 0,
    size_t                          ladder_slab_top = 0);

// Tail recovery may pin a band top on a layer this nozzle never owns (the geometric stack top after
// a colour disappears). Pull top_idx down to the last layer in the band that still has material,
// and recompute merged_height. Returns false when no such layer exists, the leftover is a single
// step, or the shortened height is outside the printable window: the caller then abandons the band
// instead of falling back to the base layer height on every step.
//
// has_material is indexed by layer; it must cover [bottom_idx, top_idx].
bool pull_adaptive_band_top_to_material(
    AdaptiveLayerBand                &band,
    const std::vector<double>        &layer_heights,
    const AdaptiveLayerHeightRange   &height_range,
    const std::vector<unsigned char> &has_material);

// Cut a continuous Z span into printable groups as close as possible to preferred_band_size. Used by the
// wipe tower, which merges whole slabs and has no per-region geometry to decimate.
bool split_adaptive_layer_span(
    const std::vector<double>              &layer_heights,
    size_t                                  bottom_idx,
    size_t                                  top_idx,
    size_t                                  preferred_band_size,
    const AdaptiveLayerHeightRange         &height_range,
    std::vector<std::pair<size_t, size_t>> &groups);

// ---- EdgeSlicer additions (not in BambuStudio) ----------------------------------------------------------------

// The band reference nozzle: the smallest nonzero diameter among the given filaments (0-based ids).
// It is the ratio denominator for adaptive_layer_band_size(), not the height the stack is sliced at.
// 0 when none resolves to a positive diameter.
double adaptive_band_reference_nozzle(const PrintConfig &print_config, const std::vector<unsigned int> &filament_ids);

// The printable window of the nozzle 1-based `filament_id` prints with: Bambu's [0.2d, 0.7d] window, narrowed by
// the min_layer_height / max_layer_height of the PHYSICAL extruder the filament maps to
// (physical_extruder_for_filament, so filament_nozzle_assignment is honored and slots past the nozzle count do not
// fall back to extruder 0 via get_at() - the pitfall Bambu's comment above warns about). An unmapped mixed
// virtual filament id still falls back to nozzle 0, so that failure mode is a silently wrong nozzle rather
// than a crash. Zero or negative limits are ignored. If the two windows do not overlap the Bambu window is
// returned unchanged.
//
// Consistency with Orca #17000 (equal_layering): after #17000 the prime tower no longer requires objects to share
// min/max_layer_height; it only requires one base layer grid. The per-nozzle limits that equal_layering stopped
// comparing are enforced here instead, per band, so every nozzle keeps its own window while all of them stay on the
// one shared grid the wipe tower syncs to.
AdaptiveLayerHeightRange adaptive_layer_height_range_for_filament(const PrintConfig &print_config, unsigned int filament_id);

// The per-nozzle clamp the live planner sizes every band with. The window of the nozzle
// that prints 1-based `filament_id`, narrowed by min_layer_height / max_layer_height as follows:
//   * extruder-sized vectors (the normal layout): the slot of the physical extruder the filament maps to, and only
//     when that extruder's preset nozzle IS the resolved diameter. A rack slot of another size (H3C P4/P9) is a
//     different nozzle, so the preset's pair does not apply to it.
//   * filament-sized vectors (Preset::normalize under single_extruder_multi_material): the tightest pair over the
//     filament asked about and every filament of `used_filament_ids` (0-based) on the same nozzle - an AMS whose
//     filaments 1 and 5 share a nozzle with different limits gets the larger minimum and the smaller maximum.
//   * a slot past the end of the vector is ignored, never read through get_at()'s values.front() fallback.
// adaptive_layer_height_range_for_filament() is this with no other filament on the nozzle.
AdaptiveLayerHeightRange adaptive_layer_height_range_for_nozzle(const PrintConfig               &print_config,
                                                                unsigned int                     filament_id,
                                                                const std::vector<unsigned int> &used_filament_ids);

// The layer height limits the plate's layer height is held to when the finest nozzle a used filament prints through is
// a rack slot of another size than its extruder's mounted nozzle (H3C P4/P9). The printer preset's min/max_layer_height
// describe the mounted nozzle only, and the finest nozzle prints every layer at the plate's layer height, so its window
// (adaptive_layer_height_range_for_nozzle) is the limit, as a single nozzle of that size is held to its preset's limits.
// `used_filaments` are 1-based. Returns false and leaves `out` alone otherwise.
struct RackLayerHeightLimit
{
    double       min_height { 0. };
    double       max_height { 0. };
    double       nozzle_diameter { 0. };
    unsigned int filament_id { 0 }; // 1-based
};
bool rack_nozzle_layer_height_limits(const PrintConfig &print_config, const std::vector<unsigned int> &used_filaments,
                                     RackLayerHeightLimit &out);

// The window a merging nozzle's ladder is actually cut in. The per-nozzle clamp above is kept when it holds two
// consecutive band heights on the base grid (k and k + 1 layers), which is what lets any long enough run be cut.
// A clamp that holds one only - a 0.8 with min_layer_height 0.24 at 0.2 layers takes 0.4 slabs and nothing else -
// cannot cut an odd run, and the ladder would come back empty: every layer of the region above the first would be
// suppressed. Then the ceiling is relaxed to the nozzle diameter (the 1.0D ceiling orphan absorption already
// allows, keeping the configured minimum), and if that still does not tile, Bambu's plain diameter window is used.
// A clamp under which the nozzle does not merge at all (band size 1) is returned unchanged.
// `ceiling` (0 = none) is a height no slab may pass: the limit of a finer nozzle that prints other lines of the same
// region at the slab's height (an outer wall, an infill). The window is then never widened past it. Where the grid holds
// no two consecutive slab heights under it, single layers are allowed as well, printed as sliced, so no layer is lost.
AdaptiveLayerHeightRange adaptive_ladder_height_range(const AdaptiveLayerHeightRange &clamp, double nozzle_diameter,
                                                      double min_nozzle_diameter, double base_layer_height, double ceiling = 0.);

// Owner report 2026-12-01 (H2D 0.8 + 0.2): on a plate with several nozzle sizes the plate's layer height is the base layer.
// The finest nozzle prints it as it is; every bigger nozzle merges whole base layers into slabs. The thinnest slab of
// `range` on that grid (k * base_layer_height, k >= 1), or 0 when no whole number of base layers lands inside it.
double adaptive_first_reachable_slab(const AdaptiveLayerHeightRange &range, double base_layer_height);

// What Print::validate warns about on a mixed plate's layer height (warnings only, no G-code change). `finest`: the base
// layer is outside the finest nozzle's range. Otherwise a bigger nozzle that no whole number of base layers fits.
struct MixedPlateLayerHeightIssue
{
    unsigned int             filament_id { 0 }; // 1-based, the first used filament on that nozzle size
    double                   nozzle_diameter { 0. };
    AdaptiveLayerHeightRange range;
    bool                     finest { false };
};
// `used_filaments` 0-based (Print::extruders()). Empty when the plate prints one nozzle size only.
std::vector<MixedPlateLayerHeightIssue> mixed_plate_layer_height_issues(const PrintConfig &print_config,
                                                                        const std::vector<unsigned int> &used_filaments,
                                                                        double base_layer_height);

// Owner hand test 2026-12-02 (H2D 0.8 + 0.2, plate at 0.1): the 0.8 printed the plate's 0.1 mm first layer and it did not
// stick. When only bigger nozzles print on the bed (the finest nozzle starts above the first layer), the plate's first
// layer is sized for the finest nozzle that does print there: half its diameter, as Bambu's stock processes do (0.4 for
// 0.8), or the largest height down to a quarter of it that the finer filaments still clear. Print::apply() writes the
// result into initial_layer_print_height, so slicing, brim, skirt, the prime tower and the G-code all share it.
// Anything that cannot be placed before slicing counts as on the bed and leaves the first layer alone: a raft on
// Default, a mixed (virtual) filament, a filament on an automatic map of a grouping printer that no per-nozzle chip
// places. Then nothing is raised and the bigger nozzle prints the plate's first layer. Support on Default prints its first
// layer with a nozzle already on the bed, so it leaves the decision to the parts.
struct MixedPlateBedFirstLayer
{
    double       height { 0. };          // the raised first layer height, 0 when nothing is raised
    double       original { 0. };        // initial_layer_print_height before
    double       nozzle_diameter { 0. }; // the finest nozzle printing on the bed
    unsigned int filament_id { 0 };      // 1-based, a filament printing on the bed with that nozzle
    double       finest_nozzle { 0. };   // the finest nozzle on the plate (not on the bed when raised)
    // Not raised because the finest nozzle prints on the bed too: the widest bed nozzle the first layer is thinner than
    // its range for and that no bed slab fits either (0 when none, the usual case: the slab covers it), and a filament on
    // it. Print::validate() warns.
    double       thin_nozzle { 0. };
    unsigned int thin_nozzle_filament { 0 };
    // That nozzle shares a region on the bed with another size (0.8 walls, 0.2 infill), which never gets a bed slab.
    bool         thin_shared_region { false };
    // A bed nozzle the first layer is too thin for gets a bed slab instead (the estimate before slicing): the prime tower
    // then runs in slabs per nozzle on every printer (owner 2026-12-02, option B), and Print::validate() says so.
    bool         bed_slab { false };

    bool raised() const { return height > 0.; }
};
MixedPlateBedFirstLayer mixed_plate_bed_first_layer(const Model &model, const DynamicPrintConfig &config);

// Test accessor for PrintObject::compute_adaptive_merge_groups(). The planner runs from PrintObject::make_perimeters()
// since step 3; this lets a unit test re-run it on a sliced object without the perimeter step.
struct AdaptiveMergePlanAccess
{
    static void compute(PrintObject &object);
};

} // namespace Slic3r

#endif
