#ifndef slic3r_Print_hpp_
#define slic3r_Print_hpp_

#include "Fill/FillAdaptive.hpp"
#include "Fill/FillLightning.hpp"
#include "PrintBase.hpp"
#include "Fill/AdaptiveInfillField.hpp"

#include "BoundingBox.hpp"
#include "Polygon.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "Flow.hpp"
#include "Point.hpp"
#include "Slicing.hpp"
#include "TriangleMeshSlicer.hpp"
#include "GCode/ToolOrdering.hpp"
#include "MultiNozzleUtils.hpp" // Ultra (dual-nozzle): NozzleGroupResult held on Print
#include "GCode/WipeTower.hpp"
#include "GCode/WipeTower2.hpp"
#include "GCode/WipeTowerEstimate.hpp"
#include "GCode/ThumbnailData.hpp"
#include "GCode/GCodeProcessor.hpp"
#include "GCode/ObjectFilamentOverrides.hpp"
#include "MultiMaterialSegmentation.hpp"
#include "ObjectID.hpp"
#include "MixedFilament.hpp"
#include "BrimSkirtReach.hpp"
#include "ExtruderAreas.hpp"
#include "ThinFeatures.hpp"
#include "NoTopLayers.hpp"
#include "PaintedInset.hpp"
#include "ResinWells.hpp"
#include "AdaptiveLayerMerge.hpp"
#include "PrintMode.hpp"
#include "libslic3r.h"

#include <Eigen/Geometry>

#include <functional>
#include <optional>
#include <set>
#include <vector>

#include "calib.hpp"

namespace Slic3r {

class GCode;
class Layer;
class ModelObject;
class ModelVolume;
class Print;
class PrintObject;
struct FilamentMapDecisionCache;
class SupportLayer;
// BBS
class TreeSupportData;
class TreeSupport;
class PresetCollection;
class PresetBundle;
struct NozzleFilamentRuleMismatch;
struct ExtrusionLayers;
namespace fins { struct WallPlan; struct FinStepPlan; }

#define MAX_OUTER_NOZZLE_DIAMETER   4
// BBS: move from PrintObjectSlice.cpp
struct VolumeSlices
{
    ObjectID                volume_id;
    std::vector<ExPolygons> slices;
};

struct groupedVolumeSlices
{
    int                     groupId = -1;
    std::vector<ObjectID>   volume_ids;
    ExPolygons              slices;
};

// Phase A local-Z dithering planner cache.
struct LocalZInterval
{
    size_t layer_id { 0 };
    double z_lo { 0.0 };
    double z_hi { 0.0 };
    double base_height { 0.0 };
    double sublayer_height { 0.0 };
    bool   has_mixed_paint { false };
    size_t first_sublayer_idx { 0 };
    size_t sublayer_count { 0 };
};

struct SubLayerPlan;
// Mixed color sublayer P3: what PrintObject::adapt_local_z_ratio_plan_to_merge_bands() did.
struct MixedRatioMergeStats
{
    size_t split_bands { 0 };         // band tops split into passes
    size_t whole_bands { 0 };         // band tops printed in one colour: no pass reached above the swallowed layers
    size_t reordered_top_bands { 0 }; // Bambu Studio order asked for (or a top surface), but the first pass had to change
};
// LocalZInterval::layer_id and SubLayerPlan::layer_id count the object's own layers. Layer::id() counts the raft's too.
size_t local_z_layer_id(const Layer &layer);
// The Local-Z interval prints through sub-layer passes: two or more, or a single Ratio pass.
bool local_z_interval_has_passes(const LocalZInterval &interval, const std::vector<SubLayerPlan> &plans);
// The 1-based filament of the top Ratio pass of mixed row `row_idx` on the layer printed at `print_z`, or 0 when
// that row has no Ratio pass there. ToolOrdering files the row's layer under it, so the layer's nominal extruder
// is the one the Ratio passes end with and no extra tool change follows them.
unsigned int local_z_ratio_last_extruder(const std::vector<LocalZInterval> &intervals, const std::vector<SubLayerPlan> &plans,
                                         size_t row_idx, double print_z);
// Like local_z_ratio_last_extruder, but only when every Ratio pass of row `row_idx` on that layer prints with one
// and the same filament (a whole-layer pass, as a Z-gradient row near 100% / 0% plans); 0 otherwise. Such a layer
// has no pass order for a prime tower's tool-change plan to disagree with, so ToolOrdering can file it under that
// filament even with a tower, instead of adding the cadence filament that would only print the tower.
unsigned int local_z_ratio_single_extruder(const std::vector<LocalZInterval> &intervals, const std::vector<SubLayerPlan> &plans,
                                           size_t row_idx, double print_z);

struct SubLayerPlan
{
    size_t layer_id { 0 };
    size_t pass_index { 0 };
    bool   split_interval { false };
    double z_lo { 0.0 };
    double z_hi { 0.0 };
    double print_z { 0.0 };
    double flow_height { 0.0 };
    size_t dependency_group { 0 };
    size_t dependency_order { 0 };
    // Mixed color sublayer (MixedSublayer.hpp): a pass of a Ratio row. Ratio passes cover the whole mixed region,
    // infill included, and may be the only plan of their layer (a layer whose minor component carried over).
    bool   ratio_pass { false };
    // The top pass of its Ratio row on this layer: ironing prints here only, once (D6).
    bool   ratio_last_pass { false };
    // How the planner ordered this Ratio row on this layer (Bambu Studio's ascending order, asked for or forced by a
    // top surface) and the gradient height position t it used (< 0: none). The AdaptiveLayerMerge band split
    // (P3, D9) re-plans the row's passes over the band heights with the same choices.
    bool   ratio_ascending { false };
    double ratio_gradient_t { -1.0 };
    // The height a Ratio pass takes its share of: the layer height, or the merged band height (P3). Every path of the
    // pass keeps pass height / this of its own flow (bridges included).
    double ratio_layer_height { 0.0 };
    std::vector<ExPolygons> painted_masks_by_extruder;
    std::vector<ExPolygons> fixed_painted_masks_by_extruder;
    ExPolygons              base_masks;
};

enum SupportNecessaryType {
    NoNeedSupp=0,
    SharpTail,
    Cantilever,
    LargeOverhang,
};

namespace FillAdaptive {
    struct Octree;
    struct OctreeDeleter;
    using OctreePtr = std::unique_ptr<Octree, OctreeDeleter>;
};

namespace FillLightning {
    class Generator;
    struct GeneratorDeleter;
    using GeneratorPtr = std::unique_ptr<Generator, GeneratorDeleter>;
}; // namespace FillLightning

// Print step IDs for keeping track of the print state.
// The Print steps are applied in this order.
enum PrintStep {
    psWipeTower,
    // Ordering of the tools on PrintObjects for a multi-material print.
    // psToolOrdering is a synonym to psWipeTower, as the Wipe Tower calculates and modifies the ToolOrdering,
    // while if printing without the Wipe Tower, the ToolOrdering is calculated as well.
    psToolOrdering = psWipeTower,
    psSkirtBrim,
    // Last step before G-code export, after this step is finished, the initial extrusion path preview
    // should be refreshed.
    psSlicingFinished = psSkirtBrim,
    psGCodeExport,
    psConflictCheck,
    psCount
};

enum PrintObjectStep {
    posSlice, posPerimeters,posEstimateCurledExtrusions, posPrepareInfill,
    posInfill, posIroning, posContouring, posSupportMaterial, posSimplifyPath, posSimplifySupportPath,
    // BBS
    posDetectOverhangsForLift,
    posSimplifyWall, posSimplifyInfill,
    posCount,
};

// Plugin-facing pipeline seams. pos* steps fire from Print::process() after the matching
// PrintObjectStep is done. psWipeTower / psSkirtBrim fire with a null object. psGCodePostProcess
// fires from the G-code export path (PostProcessor.cpp), never from process().
enum class SlicingPipelineStepPlugin {
    posSlice, posPerimeters, posEstimateCurledExtrusions, posPrepareInfill, posInfill, posIroning, posContouring,
    posSupportMaterial, posDetectOverhangsForLift, posSimplifyPath, psWipeTower, psSkirtBrim,
    // At this step the plugin edits the exported G-code file in place.
    psGCodePostProcess
};

// Which of a PrintRegion's three configured filaments an extrusion that lives in a
// LayerRegion's *fills* collection has to follow.
//
// The fills collection is not homogeneous: besides real infill it also carries the
// perimeter generator's GAP FILL, which Fill::make_fill() copies over from
// LayerRegion::thin_fills (Fill/Fill.cpp, "add thin fill regions"). Deciding the filament
// from the collection's BUCKET ("this came out of layerm->fills, so it is infill") is
// therefore wrong for gap fill; it has to be decided from the extrusion ROLE. This helper
// is that decision, shared by GCode::process_layer's two extruder-id lambdas so the rule
// exists once.
//
// EdgeSlicer surface filaments: TopSurface / BottomSurface are the visible top and bottom skins
// (top_surface_filament / bottom_surface_filament). Every switch over this enum must list them:
// a `default:` falling back to the sparse infill filament would silently print the skins with it.
// Ironing (ironing_filament) is its own source only when that key names a filament; otherwise ironing
// takes the source of the surface it irons (IronedSurface, set on the collection by Layer::make_ironing).
enum class FillFilamentSource {
    Wall,
    SolidInfill,
    SparseInfill,
    TopSurface,
    BottomSurface,
    Ironing,
};

// `role` is the role of the collection's leading entity, as GCode::process_layer reads it; `ironed` the
// surface an ironing collection irons (ExtrusionEntityCollection::ironed_surface), ignored for other roles.
FillFilamentSource fill_filament_source(const PrintRegionConfig &config, ExtrusionRole role, IronedSurface ironed = IronedSurface::Top);
// The same for a fill collection: its leading entity's role and its ironed surface.
FillFilamentSource fill_filament_source(const PrintRegionConfig &config, const ExtrusionEntityCollection &fill);

// EdgeSlicer surface filaments. The role printed with top_surface_filament: the topmost skin
// (stTop -> erTopSolidInfill). Ironing over it follows it too, through fill_filament_source().
inline bool is_top_surface_filament_role(ExtrusionRole role) { return role == erTopSolidInfill; }
// The roles printed with bottom_surface_filament: the bottommost skin (stBottom -> erBottomSurface),
// that skin printed on support (erBottomSurfaceOverSupport) and that skin bridged over air
// (stBottomBridge -> erBridgeInfill). Internal bridges (erInternalBridgeInfill) are not a visible face
// and keep the solid infill filament.
inline bool is_bottom_surface_filament_role(ExtrusionRole role)
{
    return role == erBottomSurface || role == erBottomSurfaceOverSupport || role == erBridgeInfill;
}
// The configured 1-based filament of the outer wall: outer_wall_filament, 0 = wall_filament.
int outer_wall_filament_1based(const PrintRegionConfig &config);
// The configured 1-based filament of the top / bottom skin: the surface key, 0 = the outer wall's.
int top_surface_filament_1based(const PrintRegionConfig &config);
int bottom_surface_filament_1based(const PrintRegionConfig &config);
// The configured 1-based filament of ironing over `surface`: ironing_filament, 0 = the filament of that surface
// (top / bottom surface filament, or the solid infill's: solid_infill_filament, sparse at 100% density).
int ironing_filament_1based(const PrintRegionConfig &config, IronedSurface surface);
// The configured (not mixed-resolved) 1-based filament of a fill extrusion source.
int fill_filament_source_1based(const PrintRegionConfig &config, FillFilamentSource source);
// The width of a bottom skin role (internal_solid_infill_line_width / bridge_line_width with its per-nozzle
// array) on the bottom surface filament's nozzle; see the definition in PrintRegion.cpp.
ConfigOptionFloatOrPercent bottom_surface_role_width(const PrintRegionConfig &c, const ConfigOptionFloatOrPercent &width,
                                                     const ConfigOptionFloatsOrPercents &array);

// A PrintRegion object represents a group of volumes to print
// sharing the same config (including the same assigned extruder(s))
class PrintRegion
{
public:
    PrintRegion() = default;
    PrintRegion(const PrintRegionConfig &config);
    PrintRegion(const PrintRegionConfig &config, const size_t config_hash, int print_object_region_id = -1) : m_config(config), m_config_hash(config_hash), m_print_object_region_id(print_object_region_id) {}
    PrintRegion(PrintRegionConfig &&config);
    PrintRegion(PrintRegionConfig &&config, const size_t config_hash, int print_object_region_id = -1) : m_config(std::move(config)), m_config_hash(config_hash), m_print_object_region_id(print_object_region_id) {}
    ~PrintRegion() = default;

// Methods NOT modifying the PrintRegion's state:
public:
    const PrintRegionConfig&    config() const throw() { return m_config; }
    size_t                      config_hash() const throw() { return m_config_hash; }
    // Identifier of this PrintRegion in the list of Print::m_print_regions.
    int                         print_region_id() const throw() { return m_print_region_id; }
    int                         print_object_region_id() const throw() { return m_print_object_region_id; }
	// 1-based extruder identifier for this region and role.
	unsigned int 				extruder(FlowRole role) const;
    Flow                        flow(const PrintObject &object, FlowRole role, double layer_height, bool first_layer = false) const;
    // EdgeSlicer: the sparse infill line width flow() above resolves to past the first layer, unrounded. What the adaptive
    // cubic, support cubic and lightning infill are spaced for. A mixed filament counts with its finest component's nozzle.
    double                      sparse_infill_width(const PrintObject &object) const;
    // Average diameter of nozzles participating on extruding this region.
    coordf_t                    nozzle_dmr_avg(const PrintConfig &print_config) const;
    // Average diameter of nozzles participating on extruding this region.
    coordf_t                    bridging_height_avg(const PrintConfig &print_config) const;

    // Collect 0-based extruder indices used to print this region's object.
	void                        collect_object_printing_extruders(const Print &print, std::vector<unsigned int> &object_extruders) const;
	static void                 collect_object_printing_extruders(const PrintConfig &print_config, const PrintRegionConfig &region_config, const bool has_brim, std::vector<unsigned int> &object_extruders, size_t num_filaments = 0);

// Methods modifying the PrintRegion's state:
public:
    void                        set_config(const PrintRegionConfig &config) { m_config = config; m_config_hash = m_config.hash(); }
    void                        set_config(PrintRegionConfig &&config) { m_config = std::move(config); m_config_hash = m_config.hash(); }
    void                        config_apply_only(const ConfigBase &other, const t_config_option_keys &keys, bool ignore_nonexistent = false)
                                        { m_config.apply_only(other, keys, ignore_nonexistent); m_config_hash = m_config.hash(); }
private:
    friend Print;
    friend void print_region_ref_inc(PrintRegion&);
    friend void print_region_ref_reset(PrintRegion&);
    friend int  print_region_ref_cnt(const PrintRegion&);

    PrintRegionConfig  m_config;
    size_t             m_config_hash;
    int                m_print_region_id { -1 };
    int                m_print_object_region_id { -1 };
    int                m_ref_cnt { 0 };
};

inline bool operator==(const PrintRegion &lhs, const PrintRegion &rhs) { return lhs.config_hash() == rhs.config_hash() && lhs.config() == rhs.config(); }
inline bool operator!=(const PrintRegion &lhs, const PrintRegion &rhs) { return ! (lhs == rhs); }

// Shared by PrintApply region building and the plate filament helper. A non-zero volume/object
// `extruder` overrides wall/sparse/solid, zeroes the outer wall, and ignores feature values of 0.
PrintRegionConfig region_config_from_model_volume(const PrintRegionConfig &default_or_parent_region_config,
                                                  const DynamicPrintConfig *layer_range_config,
                                                  const ModelVolume        &volume,
                                                  size_t                    num_extruders);
// The volume's own config sets a filament (extruder, or any feature filament the paint replaces, > 0).
bool model_volume_sets_filament(const ModelVolume &volume);
// A modifier with "Override paint" on that sets a filament: inside it its filament wins over colour painting.
bool model_volume_overrides_paint(const ModelVolume &volume);

template<typename T>
class ConstVectorOfPtrsAdaptor {
public:
    // Returning a non-const pointer to const pointers to T.
    T * const *             begin() const { return m_data->data(); }
    T * const *             end()   const { return m_data->data() + m_data->size(); }
    const T*                front() const { return m_data->front(); }
    // BBS
    const T*                back()  const { return m_data->back(); }
    size_t                  size()  const { return m_data->size(); }
    bool                    empty() const { return m_data->empty(); }
    const T*                operator[](size_t i) const { return (*m_data)[i]; }
    const T*                at(size_t i) const { return m_data->at(i); }
    std::vector<const T*>   vector() const { return std::vector<const T*>(this->begin(), this->end()); }
protected:
    ConstVectorOfPtrsAdaptor(const std::vector<T*> *data) : m_data(data) {}
private:
    const std::vector<T*> *m_data;
};

typedef std::vector<Layer*>       LayerPtrs;
typedef std::vector<const Layer*> ConstLayerPtrs;
class ConstLayerPtrsAdaptor : public ConstVectorOfPtrsAdaptor<Layer> {
    friend PrintObject;
    ConstLayerPtrsAdaptor(const LayerPtrs *data) : ConstVectorOfPtrsAdaptor<Layer>(data) {}
};

typedef std::vector<SupportLayer*>        SupportLayerPtrs;
typedef std::vector<const SupportLayer*>  ConstSupportLayerPtrs;
class ConstSupportLayerPtrsAdaptor : public ConstVectorOfPtrsAdaptor<SupportLayer> {
    friend PrintObject;
    ConstSupportLayerPtrsAdaptor(const SupportLayerPtrs *data) : ConstVectorOfPtrsAdaptor<SupportLayer>(data) {}
};

// Single instance of a PrintObject.
// As multiple PrintObjects may be generated for a single ModelObject (their instances differ in rotation around Z),
// ModelObject's instancess will be distributed among these multiple PrintObjects.
struct PrintInstance
{
    // Parent PrintObject
    PrintObject 		*print_object;
    // Source ModelInstance of a ModelObject, for which this print_object was created.
	const ModelInstance *model_instance;
	// Shift of this instance's center into the world coordinates.
	Point 				 shift;
    
    BoundingBoxf3   get_bounding_box();
    Polygon get_convex_hull_2d();
    // SoftFever
    //
    // instance id
    // Numbered by GCode::assign_object_and_instance_ids() before any G-code is written. Default
    // to 0 so that a PrintInstance built anywhere else can never carry an indeterminate label.
    size_t               id{0};
    // Orca: unique id used by marlin/rrf cancel object feature
    size_t               unique_id{0};

    //BBS: instance_shift is too large because of multi-plate, apply without plate offset.
    Point shift_without_plate_offset() const;
};

typedef std::vector<PrintInstance> PrintInstances;

// Bridge over infill: the direction (radians) a bridge over bridged_area is to run in when nothing else sets it, by a
// vote of the nearest of the anchors every 2 mm or so along its outline. Declared here for the unit tests.
double determine_bridging_angle(const Polygons &bridged_area, const Lines &anchors);

class PrintObjectRegions
{
public:
    // Bounding box of a ModelVolume transformed into the working space of a PrintObject, possibly
    // clipped by a layer range modifier.
    // Only Eigen types of Nx16 size are vectorized. This bounding box will not be vectorized.
    static_assert(sizeof(Eigen::AlignedBox<float, 3>) == 24, "Eigen::AlignedBox<float, 3> is not being vectorized, thus it does not need to be aligned");
    using BoundingBox = Eigen::AlignedBox<float, 3>;
    struct VolumeExtents {
        ObjectID             volume_id;
        BoundingBox          bbox;
    };

    struct VolumeRegion
    {
        // ID of the associated ModelVolume.
        const ModelVolume   *model_volume { nullptr };
        // Index of a parent VolumeRegion.
        int                  parent { -1 };
        // Pointer to PrintObjectRegions::all_regions, null for a negative volume.
        PrintRegion         *region { nullptr };
        // Pointer to VolumeExtents::bbox.
        const BoundingBox   *bbox { nullptr };
        // To speed up merging of same regions.
        const VolumeRegion  *prev_same_region { nullptr };
    };

    struct PaintedRegion
    {
        // 1-based extruder identifier.
        unsigned int     extruder_id;
        // Index of a parent VolumeRegion.
        int              parent { -1 };
        // Pointer to PrintObjectRegions::all_regions.
        PrintRegion     *region { nullptr };
    };

    struct LayerRangeRegions;

    struct FuzzySkinPaintedRegion
    {
        enum class ParentType { VolumeRegion, PaintedRegion };

        ParentType   parent_type { ParentType::VolumeRegion };
        // Index of a parent VolumeRegion or PaintedRegion.
        int          parent { -1 };
        // Pointer to PrintObjectRegions::all_regions.
        PrintRegion *region { nullptr };

        PrintRegion *parent_print_object_region(const LayerRangeRegions &layer_range) const;
        int          parent_print_object_region_id(const LayerRangeRegions &layer_range) const;
    };

    // One slice over the PrintObject (possibly the whole PrintObject) and a list of ModelVolumes and their bounding boxes
    // possibly clipped by the layer_height_range.
    struct LayerRangeRegions
    {
        t_layer_height_range        layer_height_range;
        // Config of the layer range, null if there is just a single range with no config override.
        // Config is owned by the associated ModelObject.
        const DynamicPrintConfig*   config { nullptr };
        // Volumes sorted by ModelVolume::id().
        std::vector<VolumeExtents>  volumes;

        // Sorted in the order of their source ModelVolumes, thus reflecting the order of region clipping, modifier overrides etc.
        std::vector<VolumeRegion>           volume_regions;
        std::vector<PaintedRegion>          painted_regions;
        std::vector<FuzzySkinPaintedRegion> fuzzy_skin_painted_regions;

        bool has_volume(const ObjectID id) const {
            auto it = lower_bound_by_predicate(this->volumes.begin(), this->volumes.end(), [id](const VolumeExtents &l) { return l.volume_id < id; });
            return it != this->volumes.end() && it->volume_id == id;
        }
    };

    std::vector<std::unique_ptr<PrintRegion>>   all_regions;
    std::vector<LayerRangeRegions>              layer_ranges;
    // Transformation of this ModelObject into one of the associated PrintObjects (PrintObjects derived from a single modelObject usually differ by a Z rotation only).
    // This transformation is used to calculate VolumeExtents.
    Transform3d                                 trafo_bboxes;
    // Edge: those of the copies that differ by more (another size or tilt). The extents cover them too.
    std::vector<Transform3d>                    trafos_bboxes_other;
    std::vector<ObjectID>                       cached_volume_ids;

    void ref_cnt_inc() { ++ m_ref_cnt; }
    void ref_cnt_dec() { if (-- m_ref_cnt == 0) delete this; }
    void clear() {
        all_regions.clear();
        layer_ranges.clear();
        cached_volume_ids.clear();
    }

private:
    friend class PrintObject;
    // Number of PrintObjects generated from the same ModelObject and sharing the regions.
    // ref_cnt could only be modified by the main thread, thus it does not need to be atomic.
    size_t                                      m_ref_cnt{ 0 };
};

// How colour painting shadows a modifier's filament. Pure so the selection logic can be tested.
//  region_is_alias: the modifier overrides nothing (its region is its parent's own).
//  sets_filament: the modifier carries an explicit filament/extruder.
//  filament_differs: its region's filament differs from the parent region's.
//  overlaps_painted: the part it overlaps carries colour painting.
//  overrides_paint: "Override paint" is on (and the modifier sets a filament), so paint does not shadow it.
enum class ModifierPaintNote { None, SameFilamentPainted, FilamentOverriddenByPaint };
ModifierPaintNote classify_modifier_paint_note(bool region_is_alias, bool sets_filament, bool filament_differs, bool overlaps_painted,
                                               bool overrides_paint = false);

class PrintObject : public PrintObjectBaseWithState<Print, PrintObjectStep, posCount>
{
private: // Prevents erroneous use by other classes.
    typedef PrintObjectBaseWithState<Print, PrintObjectStep, posCount> Inherited;

public:
    // Mixed nozzle sizes, first slab: the object's layer 0 rests on the bed (no raft), so a nozzle too coarse for that
    // layer may print a bed slab there that takes the first layer settings (adaptive_first_slab_top()).
    bool bed_slab_allowed() const { return ! m_slicing_params.has_raft(); }
    // The object lies on the bed only with such slabs: no other filament prints on its first layer.
    bool lies_on_bed_slabs() const;

    // Size of an object: XYZ in scaled coordinates. The size might not be quite snug in XY plane.
    const Vec3crd&               size() const			{ return m_size; }
    const PrintObjectConfig&     config() const         { return m_config; }
    void                         configBrimWidth(double m)      {m_config.brim_width.value = m; }
    ConstLayerPtrsAdaptor        layers() const         { return ConstLayerPtrsAdaptor(&m_layers); }
    ConstSupportLayerPtrsAdaptor support_layers() const { return ConstSupportLayerPtrsAdaptor(&m_support_layers); }
    const Transform3d&           trafo() const          { return m_trafo; }
    // Trafo with the center_offset() applied after the transformation, to center the object in XY before slicing.
    Transform3d                  trafo_centered() const
        { Transform3d t = this->trafo(); t.pretranslate(Vec3d(- unscale<double>(m_center_offset.x()), - unscale<double>(m_center_offset.y()), 0)); return t; }
    const PrintInstances&        instances() const      { return m_instances; }
    // Orca: Bounding box of each connected body, indexed by Layer::lslices_separated_component_ids.
    const std::vector<BoundingBox>& separated_body_bboxes() const { return m_separated_body_bboxes; }
    PrintInstances &instances() { return m_instances; }

    // Whoever will get a non-const pointer to PrintObject will be able to modify its layers.
    LayerPtrs&                   layers()               { return m_layers; }
    SupportLayerPtrs&            support_layers()       { return m_support_layers; }

    template<typename PolysType>
    static void remove_bridges_from_contacts(
        const Layer* lower_layer,
        const Layer* current_layer,
        float extrusion_width,
        PolysType* overhang_regions,
        float max_bridge_length = scale_(10),
        bool break_bridge=false);

    // Bounding box is used to align the object infill patterns, and to calculate attractor for the rear seam.
    // The bounding box may not be quite snug.
    BoundingBox                  bounding_box() const   { return BoundingBox(Point(- m_size.x() / 2, - m_size.y() / 2), Point(m_size.x() / 2, m_size.y() / 2)); }
    // Height is used for slicing, for sorting the objects by height for sequential printing and for checking vertical clearence in sequential print mode.
    // The height is snug.
    coord_t 				     height() const         { return m_size.z(); }
    double                      max_z() const         { return m_max_z; }
    // Orca #17445: top of the printed object above the bed, scaled: object_print_z_max of the slicing
    // parameters, so the raft and the Z shrinkage compensation count, as in the printable-height check
    // of Print::validate(). (Edge has no belt printers, which upstream measures by the model's top.)
    double                      print_z_max() const;
    // Centering offset of the sliced mesh from the scaled and rotated mesh of the model.
    const Point& 			     center_offset() const  { return m_center_offset; }
    const AdaptiveInfillField*       adaptive_infill_field(AdaptiveInfillMode mode) const { return m_adaptive_infill_fields[size_t(mode)].get(); }

    // BBS
    void generate_support_preview();
    // Edge (support highlight, phase 5): run the object steps the support generators' overhang
    // detection reads (slicing, perimeters and the infill preparation, which bridge removal reads)
    // and then only that detection - normal or tree, as the object's config says - so each layer's
    // Layer::support_overhangs holds exactly what the generator would hold up. No support layers
    // are made. For a private Print in a background job (the support painting highlight).
    void detect_support_overhangs_only();
    // Edge (support highlight, phase 6): after detect_support_overhangs_only(), generate the support
    // itself (the support step's generator, without the side stabilizers), so a tree's real contact
    // can be read from the support layers. For the same private Print.
    void generate_support_for_preview();
    const std::vector<VolumeSlices>& firstLayerObjSlice() const { return firstLayerObjSliceByVolume; }
    std::vector<VolumeSlices>& firstLayerObjSliceMod() { return firstLayerObjSliceByVolume; }
    const std::vector<groupedVolumeSlices>& firstLayerObjGroups() const { return firstLayerObjSliceByGroups; }
    std::vector<groupedVolumeSlices>& firstLayerObjGroupsMod() { return firstLayerObjSliceByGroups; }

    bool                         has_brim() const       {
        return ((this->config().brim_type != btNoBrim && this->config().brim_width.value > 0.) || this->config().brim_type == btAutoBrim
            || (this->config().brim_type == btPainted && !this->model_object()->brim_points.empty()))
            && ! this->has_raft();
    }

    // BBS
    const ExtrusionEntityCollection& object_skirt() const {
        return m_skirt;
    }

    // This is the *total* layer count (including support layers)
    // this value is not supposed to be compared with Layer::id
    // since they have different semantics.
    size_t 			total_layer_count() const { return this->layer_count() + this->support_layer_count(); }
    size_t 			layer_count() const { return m_layers.size(); }
    void 			clear_layers();
    const Layer* 	get_layer(int idx) const { return m_layers[idx]; }
    Layer* 			get_layer(int idx) 		 { return m_layers[idx]; }
    // Get a layer exactly at print_z.
    const Layer*	get_layer_at_printz(coordf_t print_z) const;
    Layer*			get_layer_at_printz(coordf_t print_z);
    // Get a layer approximately at print_z.
    const Layer*	get_layer_at_printz(coordf_t print_z, coordf_t epsilon) const;
    Layer*			get_layer_at_printz(coordf_t print_z, coordf_t epsilon);
    int             get_layer_idx_get_printz(coordf_t print_z, coordf_t epsilon);
    // BBS
    const Layer*    get_layer_at_bottomz(coordf_t bottom_z, coordf_t epsilon) const;
    Layer*          get_layer_at_bottomz(coordf_t bottom_z, coordf_t epsilon);

    // Get the first layer approximately bellow print_z.
    const Layer*	get_first_layer_bellow_printz(coordf_t print_z, coordf_t epsilon) const;

    // print_z: top of the layer; slice_z: center of the layer.
    Layer*          add_layer(int id, coordf_t height, coordf_t print_z, coordf_t slice_z);

    // BBS
    SupportLayer* add_tree_support_layer(int id, coordf_t height, coordf_t print_z, coordf_t slice_z);
    std::shared_ptr<TreeSupportData> alloc_tree_support_preview_cache();
    void clear_tree_support_preview_cache() { m_tree_support_preview_cache.reset(); }
    const std::vector<LocalZInterval>& local_z_intervals() const { return m_local_z_intervals; }
    const std::vector<SubLayerPlan>&   local_z_sublayer_plan() const { return m_local_z_sublayer_plan; }
    void                                set_local_z_plan(std::vector<LocalZInterval> intervals, std::vector<SubLayerPlan> sublayers)
    {
        m_local_z_intervals = std::move(intervals);
        m_local_z_sublayer_plan = std::move(sublayers);
        m_local_z_plan_before_merge.reset();
    }
    void                                clear_local_z_plan()
    {
        m_local_z_intervals.clear();
        m_local_z_sublayer_plan.clear();
        m_local_z_plan_before_merge.reset();
    }
    // Mixed color sublayer P3 (D9): re-plan the Ratio rows whose region AdaptiveLayerMerge merged into bands, so
    // their passes split each band patch's height on its top and skip the swallowed footprint. Runs right after
    // compute_adaptive_merge_groups(); idempotent (the slice-time plan is kept and restored first).
    MixedRatioMergeStats                adapt_local_z_ratio_plan_to_merge_bands();

    size_t          support_layer_count() const { return m_support_layers.size(); }
    void            clear_support_layers();
    SupportLayer*   get_support_layer(int idx) { return idx<m_support_layers.size()? m_support_layers[idx]:nullptr; }
    const SupportLayer* get_support_layer_at_printz(coordf_t print_z, coordf_t epsilon) const;
    SupportLayer*   get_support_layer_at_printz(coordf_t print_z, coordf_t epsilon);
    SupportLayer*   add_support_layer(int id, int interface_id, coordf_t height, coordf_t print_z);
    SupportLayerPtrs::iterator insert_support_layer(SupportLayerPtrs::iterator pos, size_t id, size_t interface_id, coordf_t height, coordf_t print_z, coordf_t slice_z);
    // A support layer of this object that the object does not hold: a per-object prime tower keeps its tower-only layers
    // in its WipeTowerData (virtual_support_layers) and frees them with delete_detached_support_layer().
    SupportLayer*   new_detached_support_layer(size_t id, size_t interface_id, coordf_t height, coordf_t print_z, coordf_t slice_z);
    static void     delete_detached_support_layer(SupportLayer *layer);

    // Initialize the layer_height_profile from the model_object's layer_height_profile, from model_object's layer height table, or from slicing parameters.
    // Returns true, if the layer_height_profile was changed.
    static bool     update_layer_height_profile(const ModelObject &model_object,
                                                const SlicingParameters &slicing_parameters,
                                                std::vector<coordf_t> &layer_height_profile,
                                                const PrintObject *print_object = nullptr);

    // Collect the slicing parameters, to be used by variable layer thickness algorithm,
    // by the interactive layer height editor and by the printing process itself.
    // The slicing parameters are dependent on various configuration values
    // (layer height, first layer height, raft settings, print nozzle diameter etc).
    const SlicingParameters&    slicing_parameters() const { return m_slicing_params; }
    // Orca: XYZ shrinkage compensation has introduced the const Vec3d &object_shrinkage_compensation parameter to the function below
    static SlicingParameters    slicing_parameters(const DynamicPrintConfig &full_config, const ModelObject &model_object, float object_max_z, const Vec3d &object_shrinkage_compensation);

    // How many of this object's layers are the solid bottom of a spiral vase, for a region with these settings:
    // bottom_shell_layers of them, and as many more as it takes for the bottom to be bottom_shell_thickness thick.
    // Every place that tells the bottom of a vase from its spiral asks this: the slicing mode of a layer, its
    // walls, the surfaces and shells that are detected, and the layers the G-code spirals.
    size_t                      spiral_vase_bottom_layers(const PrintRegionConfig &region_config) const;

    size_t                      num_printing_regions() const throw() { return m_shared_regions->all_regions.size(); }
    const PrintRegion&          printing_region(size_t idx) const throw() { return *m_shared_regions->all_regions[idx].get(); }
    //FIXME returing all possible regions before slicing, thus some of the regions may not be slicing at the end.
    std::vector<std::reference_wrapper<const PrintRegion>> all_regions() const;
    const PrintObjectRegions*   shared_regions() const throw() { return m_shared_regions; }

    static bool                 has_support(const PrintObjectConfig &config)          { return config.enable_support || config.enforce_support_layers > 0; }
    static bool                 has_raft(const PrintObjectConfig &config)             { return config.raft_layers > 0; }
    static bool                 has_support_material(const PrintObjectConfig &config) { return has_support(config) || has_raft(config); }
    static bool                 has_stabilizers(const PrintObjectConfig &config)      { return config.stabilizer_supports.value != smOff; }
    static bool                 has_fins(const PrintObjectConfig &config)             { return config.support_fins.value != sfmOff; }
    static bool                 has_fin_walls(const PrintObjectConfig &config)        { return config.support_fin_walls.value != sfwOff; }
    // Brim fins (Support/BrimFins.hpp): wedges at the first layer's corners, printed as support.
    static bool                 has_brim_fins(const PrintObjectConfig &config)        { return config.brim_fins.value != bfmOff; }
    // Support-role additions that print without Enable supports: side stabilizers, support fins, fin walls and brim fins.
    // SupportActivity.hpp mirrors this for the Plater's per-plate filament checks; add a new add-on there too.
    // Brim fins belong here so the brim keeps out of their foot (Brim.cpp keeps out of first-layer support only for
    // objects that use the support filament) and the support filament is in the tool ordering.
    static bool                 has_support_addons(const PrintObjectConfig &config)   { return has_stabilizers(config) || has_fins(config) || has_fin_walls(config) || has_brim_fins(config); }
    bool                        has_support()           const { return has_support(m_config); }
    bool                        has_raft()              const { return has_raft(m_config); }
    // Per-object Auto-Drop (D6): the height of the first object layer that has slices when the object floats above the bed
    // (its first layer is empty and its lowest point is at least AUTO_DROP_FLOATING_Z up), otherwise nothing. Needs posSlice.
    std::optional<double>       floating_gap() const;
    bool                        has_support_material()  const { return has_support_material(m_config); }
    // Side stabilizers (Support/Stabilizers.hpp) are configured for this object. They do NOT need
    // Enable supports: they print as support-role extrusions of their own, so with supports off the
    // support step runs in a stabilizers-only mode (no support, interface or raft is made).
    bool                        has_stabilizers()       const { return has_stabilizers(m_config); }
    // Support fins (Support/Fins.hpp) are configured for this object. Like the stabilizers they print as
    // support-role extrusions of their own, with or without Enable supports.
    bool                        has_fins()              const { return has_fins(m_config); }
    // Brim fins (Support/BrimFins.hpp) are configured for this object.
    bool                        has_brim_fins()         const { return has_brim_fins(m_config); }
    // The brim fins' first-layer footprint (bodies and webs, object coordinates), set by the support step; empty when
    // none were printed. The brim step checks it against neighbours, the tower and the bed edge.
    const ExPolygons&           brim_fin_foot()         const { return m_brim_fin_foot; }
    // Overhang fin walls (Support/FinWalls.hpp): walls standing on the bed under overhangs, support-role
    // extrusions like the fins, with or without Enable supports.
    bool                        has_fin_walls()         const { return has_fin_walls(m_config); }
    // Fin walls are generated for this object: configured, no raft, at least two layers and not sharing
    // another object's support. The same gate decides the walls' blockers and their emission, so an
    // overhang a wall holds never ends up with neither a wall nor support.
    bool                        fin_walls_active()      const;
    // Appends what the fin walls hold (FinWalls.hpp, per object layer) to the support generators' blocker
    // layers, so the overhangs the walls hold get no other support (owner D3 a). No-op unless
    // fin_walls_active(); call it before a site expands its blockers.
    void                        append_fin_wall_blockers(std::vector<Polygons> &blockers) const;
    // The fin walls of this object, planned and sliced with nothing but support blockers in the way (null
    // unless fin_walls_active()). Kept while the support step runs, so the generators, the displacement and
    // the emission read one plan; computed afresh at any other time (the slice-time surface classifier).
    std::shared_ptr<const fins::WallPlan> fin_wall_plan() const;
    // Appends the fin walls' footprint, grown by the fin gap and a support line, to `obstacles` (per object layer):
    // what the organic tree's branches route around (TreeModelVolumes anti-overhang). No-op unless fin_walls_active().
    void                        append_fin_wall_obstacles(std::vector<Polygons> &obstacles) const;
    // The support fins of this object for one support step (Support/Fins.hpp FinStepPlan): planned and sliced with
    // the blockers once while posSupportMaterial runs and shared by the displacement, the fin walls and the live
    // fins; computed afresh at any other time. Null unless support_fins is on (and no raft, two layers or more).
    std::shared_ptr<const fins::FinStepPlan> fin_step_plan(const std::function<void()> &throw_if_canceled = {}) const;
    // Stabilizers or fins: support-role extrusions with the support filament (never the interface
    // filament) whether or not supports are on.
    bool                        has_support_addons()    const { return has_support_addons(m_config); }
    // Something prints with the support filament: supports, a raft, stabilizers or fins. The support
    // INTERFACE filament is used only when has_support_material().
    bool                        uses_support_filament() const { return this->has_support_material() || this->has_support_addons(); }
    // Checks if the model object is painted using the multi-material painting gizmo.
    // EdgeSlicer print modes: in Single / Copy / Mirror the colour paint is ignored, so the object is not painted.
    bool                        is_mm_painted()         const;
    // Checks if the model object is painted using the fuzzy skin painting gizmo.
    bool                        is_fuzzy_skin_painted() const { return this->model_object()->is_fuzzy_skin_painted(); }
    // Paint Depth Stage 2 (Task 3 item 1, docs/superpowers/specs/2026-08-31-paint-depth-design.md
    // Stage 2(a), docs/superpowers/plans/2026-08-31-paint-depth.md Task 3 item 1): true when this
    // object has painted regions AND paint depth is bounded (paint_depth_mode != unlimited) - i.e.
    // bleed path (c), bare dark/light Z interfaces. When true, PrintObject.cpp's
    // detect_surfaces_type() and discover_vertical_shells() treat the object as if
    // interface_shells were enabled (solid skin at every region boundary, color boundaries
    // included), the same mechanism the "Interface shells" setting already provides - see those
    // call sites for why this OR's into interface_shells rather than reclassifying only
    // paint-caused boundaries (LayerRegion::slices carries no "why did this region differ"
    // provenance to distinguish a color split from an unrelated modifier/volume split).
    bool                        has_bounded_paint_depth() const { return this->is_mm_painted() && m_config.paint_depth_mode.value != pdmUnlimited; }

    // returns 0-based indices of extruders used to print the object (without brim, support and other helper extrusions)
    std::vector<unsigned int>   object_extruders() const;

    // Called by make_perimeters()
    void slice();
    // For PaintedInset::make_permanent(), on a print object that is used for nothing else: slices it and tells what the painted
    // insets cut.
    PaintedInset::Pockets find_painted_inset_pockets();

    // Ultra (support groups): a set of MODEL_PART volumes that resolve to the same support
    // configuration. Group 0 is always the default group - the object's own Support settings -
    // even when no part carries an override, so downstream code can always address it.
    // docs/superpowers/plans/2026-09-02-support-sets-and-groups.md 3.4.
    struct SupportGroup {
        // Display name. "" = the default group (parts with no support_group key).
        std::string                      name;
        // The object's PrintObjectConfig with this group's part-level support overrides applied.
        PrintObjectConfig                config;
        // The MODEL_PART volumes resolving to this group, in ModelObject::volumes order.
        std::vector<const ModelVolume*>  volumes;
        // Per object layer, the union of `volumes` sliced at that layer's slice_z. Empty until
        // Stage 3 fills it; nothing in Stage 2 reads it. MODEL_PART volumes only: the part pass of
        // support_group_claims() reads it to keep one group's claim off another group's part.
        std::vector<Polygons>            mask;
        // Modifier support groups: the labelled PARAMETER_MODIFIER volumes resolving to this group,
        // in ModelObject::volumes order. Empty for every object without one, which is what keeps
        // the claim builder on today's part-only path. They are sliced one by one (not into a
        // group mask) because the later modifier in the object list wins across groups (D4).
        std::vector<const ModelVolume*>  modifier_volumes;
        // Modifier support groups, D5 (tests/design_modifier_support_groups.md 3.3): filled by
        // support_group_claims() only when the object has a labelled modifier, empty otherwise.
        // Per modifier_volumes entry, per object layer: the area that modifier took in the
        // modifier pass. support_group_resolve_slivers() edits it with the claims.
        std::vector<std::vector<Polygons>> modifier_claims;
        // Per object layer: this group's part-pass claim BEFORE the modifier claims were cut out
        // of it, i.e. who owns a spot when no modifier is there. A modifier sliver goes back to it.
        std::vector<Polygons>            part_claim;
    };
    // Modifier support groups (tests/design_modifier_support_groups.md 2.2, D8): true for a volume
    // that takes part in support groups - every MODEL_PART, plus a plain modifier carrying a
    // non-empty support_group label. An unlabelled modifier's stray support keys stay inert, and
    // enforcers, blockers and negative volumes never carry a group.
    static bool                 volume_carries_support_group(const ModelVolume &volume);
    // The 0-based interface extruders the support groups of `object` pin, other than
    // `object_interface_filament` (1-based, 0 = follows the object). Slots above `num_filaments`
    // are left out (they are reported by support_group_unresolvable_interface_filaments()).
    // Static so PrintApply can ask before any PrintObject exists.
    static std::vector<unsigned int> support_group_interface_extruders(const ModelObject &object, int object_interface_filament,
                                                                       unsigned int num_filaments = unsigned(-1));
    // Groups keyed by RESOLVED config, not by name: two parts land in the same group iff their
    // configs do not differ over the part-level support key set. A part whose override happens to
    // equal the object value therefore collapses into the default group and size() stays 1, which
    // is the whole of the off-mode guarantee - callers must take today's code path unchanged when
    // size() == 1.
    std::vector<SupportGroup>   support_groups() const;
    // True when any MODEL_PART volume of `object` asks for a soluble interface. See 3.6: a
    // per-part top Z distance cannot be honoured, so the strictest group wins object-wide.
    static bool                 support_groups_want_soluble(const ModelObject &object);
    // Ultra (support groups, plan Stage 3 3.2): fill SupportGroup::mask - per object layer, the
    // union of that group's volumes sliced at the layer's slice_z. Every group gets its own parts,
    // group 0 included: it is the complement at CLAIM level, not at mask level, and its own
    // footprint is what stops another group's claim from reaching across it. A no-op when
    // `groups.size() <= 1`, so the off-mode path never slices anything extra.
    void                        support_group_masks(std::vector<SupportGroup> &groups) const;
    // Ultra (support groups, plan Stage 3 3.7 / R3.5): true when some MODEL_PART volume pins a
    // support interface filament of its own, different from the object's. Both the Chameleon pass
    // and WipingExtrusions write / repaint the same SupportLayer::interface_by_extruder map this
    // feature owns, so both stand down for such an object.
    bool                        has_support_group_interface_filament() const;
    // Ultra (support groups): the 0-based extruders a support group pins for its own interface -
    // sorted, unique, and empty for every object without such a group. Those extruders belong to
    // one part's interface and to nothing else, so nobody else's "don't care" support may resolve
    // to them; GCode.cpp's support-extruder resolution excludes them for that reason.
    std::vector<unsigned int>   support_group_interface_extruders() const;
    // The same, minus slots above `num_filaments` (those cannot print; they are reported instead).
    std::vector<unsigned int>   support_group_interface_extruders_in_range(unsigned int num_filaments) const
    {
        return this->model_object() == nullptr || this->print_mode_forced() ? std::vector<unsigned int>() :
            support_group_interface_extruders(*this->model_object(), m_config.support_interface_filament.value, num_filaments);
    }
    // EdgeSlicer print modes: true while the print is in Single / Copy / Mirror (one filament, no tool change).
    bool                        print_mode_forced() const;
    // Ultra (support groups, plan Stage 4b): true when some support group asks for a different
    // number of interface layers than the object does. Classic tree supports cannot honour that -
    // the roof layer count comes out of influence-area propagation in draw_circles(), object-wide -
    // so the user is told rather than left wondering. Organic trees and normal supports do honour
    // it, and never raise the notice.
    bool                        has_support_group_interface_layer_override() const;
    // Ultra (support groups, Stage 5): the name of the group that makes the WHOLE object soluble
    // through the rule of plan 3.6, or "" when no group does (and "" when the user asked for a
    // zero gap themselves - there is nothing to tell them then).
    std::string                 support_group_soluble_name() const;
    // Ultra (support groups, Stage 5 / R3.4): the 0-based interface extruders a group pins that
    // sit on a nozzle of a different diameter than the object's support interface. Their
    // interface is extruded at a different width, which need not tile with the object's.
    std::vector<unsigned int>   support_group_interface_extruders_other_nozzle() const;
    // Ultra (support groups, Stage 5): the 1-based interface filament slots some group asks for
    // that this printer does not have. Sorted and unique; empty on every well-formed project.
    std::vector<int>            support_group_unresolvable_interface_filaments() const;
    // Modifier support groups (design section 5, PR 3): the labelled modifiers that ask for a
    // top Z distance other than the object's. D1(a) pins them to the object's gap, so the user is
    // told. Group label (or volume name), in ModelObject::volumes order.
    std::vector<std::string>    support_group_modifier_gap_names() const;
    // Modifier support groups, PR 5 (per-area top Z distance): a labelled modifier asking for a 0 mm
    // top Z distance gets it in its own area while the rest of the object keeps the object's gap -
    // when the object has supports on a gap above 0 and they are normal supports or an organic tree.
    // Every other modifier gap still prints at the object's gap (D1(a), and the notice above).
    bool                        support_group_zero_gap_supported() const;
    bool                        support_group_honours_zero_gap(const ModelVolume &volume) const;
    // Per object layer: where a bottom surface lands on such a 0 mm interface, so detect_surfaces_type
    // prints it as a plain bottom (not a bridge), as it does object-wide at 0 mm. Empty without one.
    std::vector<Polygons>       support_group_zero_gap_bottom_areas() const;
    // Modifier support groups (PR 3): the 1-based interface filaments a group pins whose nozzle
    // cannot print this object's layer height (the nozzle's layer height window, as the
    // multi-diameter support merge reads it, does not contain it). Sorted and unique.
    std::vector<int>            support_group_interface_filaments_layer_height() const;
    // Modifier support groups (PR 3): the labelled modifiers that ended up with no support
    // interface at all - no supported surface inside them, supports off, or every piece handed
    // back as a sliver (D5). Names, in ModelObject::volumes order. Read after posSupportMaterial's
    // generator ran; it reports nothing when no generator looked (a single support group).
    std::vector<std::string>    support_group_idle_modifier_names() const;
    // Set by the support generators (support_group_resolve_slivers): the labelled modifiers that
    // kept a piece of support interface. Cleared at the start of posSupportMaterial.
    void                        set_support_group_modifiers_with_interface(std::vector<const ModelVolume*> modifiers)
        { m_support_group_modifiers_with_interface = std::move(modifiers); m_support_group_modifiers_checked = true; }

    // Modifier volumes that cannot affect this slice, by name, in ModelObject::volumes order.
    // Both are read off m_shared_regions after the regions are built, so they say what the region
    // builder ACTUALLY did rather than re-deriving it, and both are empty for a healthy object.
    //
    // Modifiers that got a region, but one identical to their parent's - they override no setting,
    // so PrintApply stored them as an alias of the parent's own PrintRegion and they cannot print
    // any differently. An extruder override is NOT counted as "no overrides": a differing extruder
    // folds into wall_filament/sparse_infill_filament/solid_infill_filament, which makes the
    // region config differ and gives the modifier a region of its own.
    std::vector<std::string>    modifiers_without_overrides() const;
    // Modifiers whose filament is shadowed by colour painting (names, ModelObject::volumes order).
    //  same_filament_painted: filament-only modifier, same filament as its parent, parent painted -
    //    a subset of modifiers_without_overrides(); the caller reports it instead of the plain notice.
    //  filament_overridden: modifier with a different filament overlapping a painted volume.
    // Painted areas are applied after modifiers (apply_mm_segmentation) and replace the filament.
    struct ModifierPaintNotes
    {
        std::vector<std::string> same_filament_painted;
        std::vector<std::string> filament_overridden;
    };
    ModifierPaintNotes          modifier_paint_notes() const;
    // Modifiers that got no region in ANY layer range - no part's extruded bounding box intersects
    // them - so their geometry never reaches the slice at all.
    std::vector<std::string>    modifiers_without_parent() const;

    // Ultra (support groups, plan Stage 3 3.1): slice an explicit set of volumes at this object's
    // layer Zs and union them per layer. This is the body slice_support_volumes() always had; that
    // function is now a two-liner over it, so enforcer / blocker behaviour is unchanged by
    // construction and support_group_masks() reuses exactly the same machinery.
    std::vector<Polygons>       slice_volumes_at_layers(const std::vector<const ModelVolume*> &volumes) const;
    // Precise Seam (Orca #12974 stage C): aliases of slice_volumes_at_layers so 7D can slice
    // one helper at a time without merging. Edge already extracted the shared body for support groups.
    std::vector<Polygons>       slice_modifier_volumes(const std::vector<const ModelVolume*> &volumes) const { return this->slice_volumes_at_layers(volumes); }
    std::vector<Polygons>       slice_single_volume(const ModelVolume *volume) const { return this->slice_volumes_at_layers({volume}); }
    // Helpers to slice support enforcer / blocker meshes by the support generator.
    std::vector<Polygons>       slice_support_volumes(const ModelVolumeType model_volume_type) const;
    std::vector<Polygons>       slice_support_blockers() const { return this->slice_support_volumes(ModelVolumeType::SUPPORT_BLOCKER); }
    // Ultra (over-support surfaces): support enforcers / blockers projected onto this object's
    // layers, built exactly the way SupportAnnotations builds them for the support generator
    // (volume slices plus the painted facets, blockers expanded by the same epsilon). Used by
    // detect_surfaces_type, which runs long before the support generator does.
    // docs/superpowers/specs/2026-09-05-over-support-surfaces.md
    void                        slice_support_annotations(std::vector<Polygons> &enforcers, std::vector<Polygons> &blockers) const;
    // Patches painted with "Paint anchor points" (EnforcerBlockerType::ANCHOR) act as painted support enforcers, so
    // support stands under them and the anchors (Support/SupportAnchors.hpp) attach: appends their per-layer projection
    // to `enforcers`, so they win over blockers exactly as enforcer paint does. No-op with Support anchors Off or no
    // anchor paint. Every site that projects the ENFORCER paint for support calls it.
    void                        append_anchor_paint_enforcers(std::vector<Polygons> &enforcers) const;
    std::vector<Polygons>       slice_support_enforcers() const { return this->slice_support_volumes(ModelVolumeType::SUPPORT_ENFORCER); }

    // Ultra (over-support surfaces / walls): the one slice-time reconstruction of "where will the
    // support generator put material under this object", shared by the bottom-face classifier
    // (detect_surfaces_type) and the wall classifier (PerimeterGenerator). Building it twice with
    // two copies of the predicate is how the two would drift apart, so there is only one.
    // docs/superpowers/specs/2026-09-05-over-support-surfaces.md
    struct OverSupportSettings
    {
        // any_region_over_support() && has_support() && support_top_z_distance > 0. Stage 5 made
        // over_support_surfaces a PrintRegionConfig key, so the switch itself is read per PART by
        // the two consumers; what this struct carries is only the object-wide half.
        bool                  on         = false;
        // An auto support type that will actually carry the overhangs it detects.
        bool                  is_auto    = false;
        // Anything to do at all: an auto type, or at least one layer with an enforcer.
        bool                  active     = false;
        // Scaled max_bridge_length where the generators refuse to support a bridgeable overhang
        // (remove_bridges_from_contacts); 0 means "nothing is bridgeable".
        coord_t               bridgeable = 0;
        std::vector<Polygons> enforcers;
        std::vector<Polygons> blockers;
    };
    OverSupportSettings         over_support_settings() const;
    // Stage 5: over_support_surfaces lives on PrintRegionConfig, so the object-wide question
    // "does any part of this object ask for the feature" needs the regions, not m_config.
    bool                        any_region_over_support() const;
    // Region of the plane that has support material under it, for the layer with this Layer::id()
    // (which starts at raft_layers(), not at 0). Returns nullptr when the feature stands down -
    // which is also every build with the switch off, so the perimeter generator's original code
    // path is taken verbatim.
    const Polygons*             over_support_below(size_t layer_id) const;
    // Scaled max_bridge_length for the perimeter-bridge refusal, 0 = nothing is bridgeable.
    coord_t                     over_support_bridgeable() const { return m_over_support_bridgeable; }

    // Helpers to project custom facets on slices
    void project_and_append_custom_facets(bool seam, EnforcerBlockerType type, std::vector<Polygons>& expolys, std::vector<std::pair<Vec3f,Vec3f>>* vertical_points=nullptr) const;

    //BBS
    // After Print::release_slice_data() (Low RAM mode) the layers are gone; this then returns what the first layer
    // gave before the release, so a released plate's sliced 3MF and send metadata stay the same.
    BoundingBox get_first_layer_bbox(float& area, float& layer_height, std::string& name);
    void         get_certain_layers(float start, float end, std::vector<LayerPtrs> &out, std::vector<BoundingBox> &boundingbox_objects);
    Points       get_instances_shift_without_plate_offset();
    PrintObject* get_shared_object() const { return m_shared_object; }
    void         set_shared_object(PrintObject *object);
    void         clear_shared_object();
    void         copy_layers_from_shared_object();
    void         copy_layers_overhang_from_shared_object();

    // BBS: Boundingbox of the first layer
    BoundingBox                 firstLayerObjectBrimBoundingBox;

    // BBS: returns 1-based indices of extruders used to print the first layer wall of objects
    std::vector<int>            object_first_layer_wall_extruders;

    // SoftFever
    size_t get_id() const { return m_id; }
    void set_id(size_t id) { m_id = id; }

    // ZAA (Z contouring): whether posContouring contours this object at all (some region has
    // zaa_enabled and no guard forbids it). Public for the G-code head clearance check.
    bool need_z_contouring() const;

    // EdgeSlicer, curved tops (CurvedTops.cpp). apply_curved_tops() cuts the planar perimeters and fills
    // under a curved block; only the perimeter step brings them back. clipped: they are cut now (reset
    // when the walls are regenerated). guard inputs: every value a curved-tops guard read on the last
    // run (curved_tops_guard_inputs()); Print::apply() regenerates the walls when they change.
    // Both are written by the slicing thread under the print's state mutex (the setters lock it) and
    // read by Print::apply(), which holds that mutex; the getters do not lock (call them from apply()
    // or with the slicing stopped).
    bool               curved_tops_clipped() const { return m_curved_tops_clipped; }
    // EdgeSlicer, thin feature notice: what the last wall step skipped or widened (ThinFeatures.hpp).
    const ThinFeatureSummary &thin_feature_summary() const { return m_thin_feature_summary; }
    // Resin wells: what the last slicing step made.
    const ResinWellsSummary  &resin_wells() const { return m_resin_wells; }
    // Painted insets: what the last slicing step made, and whether the paint asks for any (true for any paint until that step
    // has looked for specks).
    const PaintedInsetSummary &painted_insets() const { return m_painted_insets; }
    // "No top layers" paint: what became of it, complete once the supports are made.
    const NoTopLayersSummary  &no_top_layers() const { return m_no_top_layers; }
    bool                       has_painted_insets() const;
    void               set_curved_tops_clipped(bool clipped);
    const std::string &curved_tops_guard_inputs_used() const { return m_curved_tops_guard_inputs; }
    void               set_curved_tops_guard_inputs_used(std::string inputs);
    // Curved tops on (P2): Print::process() runs posContouring after posSupportMaterial for this object,
    // so the block is planned against the final support layers; a change to the supports re-plans it
    // (invalidate_step). False for every object without curved tops: their step order is unchanged.
    bool               curved_tops_after_support() const { return m_config.curved_tops_enabled.value && !m_instances.empty(); }

  private:
    // to be called from Print only.
    friend struct CurvedTopsTestAccess;
    friend class Print;
    // Test entry point to compute_adaptive_merge_groups(), so a unit test can re-plan a sliced object.
    friend struct AdaptiveMergePlanAccess;

	PrintObject(Print* print, ModelObject* model_object, const Transform3d& trafo, PrintInstances&& instances);
	~PrintObject();

    // Low RAM mode (Print::release_slice_data()): the first layer's bbox, area and height, kept for
    // get_first_layer_bbox() once the layers are freed. Valid only while the layers are released.
    struct ReleasedFirstLayer {
        bool        valid{ false };
        BoundingBox bbox;
        float       area{ 0.f };
        float       layer_height{ 0.f };
    };
    ReleasedFirstLayer      m_released_first_layer;
    // Step 1 of Print::release_slice_data(): remember the first layer while the layers (own or shared) are there.
    void                    remember_first_layer_for_release();
    // The bbox of `layer`'s slices over all instances, without the plate offset (get_first_layer_bbox()).
    BoundingBox             first_layer_instances_bbox(const Layer &layer) const;
    // Step 2: free this object's layers and support layers and mark all its steps undone, without the cancel
    // callback (nothing is running on this print). Call clear_shared_object() on every object first.
    void                    release_slice_data();

    void                    config_apply(const ConfigBase &other, bool ignore_nonexistent = false) { m_config.apply(other, ignore_nonexistent); }
    void                    config_apply_only(const ConfigBase &other, const t_config_option_keys &keys, bool ignore_nonexistent = false) { m_config.apply_only(other, keys, ignore_nonexistent); }
    PrintBase::ApplyStatus  set_instances(PrintInstances &&instances);
    // Invalidates the step, and its depending steps in PrintObject and Print.
    bool                    invalidate_step(PrintObjectStep step);
    // Invalidates all PrintObject and Print steps.
    bool                    invalidate_all_steps();
    // Invalidate steps based on a set of parameters changed.
    // It may be called for both the PrintObjectConfig and PrintRegionConfig.
    bool                    invalidate_state_by_config_options(
        const ConfigOptionResolver &old_config, const ConfigOptionResolver &new_config, const std::vector<t_config_option_key> &opt_keys);
    // If ! m_slicing_params.valid, recalculate.
    // Bottom and top of the model as this PrintObject's own instances place it (ModelObject::min_z() / max_z() are the
    // first instance's, which can be a copy of another size).
    std::pair<double, double> model_min_max_z() const;
    void                    update_slicing_parameters();

    static PrintObjectConfig object_config_from_model_object(const PrintObjectConfig &default_object_config, const ModelObject &object, size_t num_extruders);

private:
    void make_perimeters();
    // Mixed-layer-height band merge (BambuStudio v02.09.01.70 PrintObject::compute_adaptive_merge_groups()).
    // Decides which layers each wall region keeps and records the decision in
    // LayerRegion::adaptive_merge_patches. It may mutate LayerRegion::slices, so it is only safe to call from the
    // perimeter step, which calls it on every mixed-diameter plate before generating walls.
    // Re-review R2: with `bed_slab_nozzles` set it only lists the nozzles this object gives a bed slab (a region of that
    // nozzle slabs from the bed, or support set to that nozzle's filament on an object without a raft) and changes nothing.
    void compute_adaptive_merge_groups(std::vector<double> *bed_slab_nozzles = nullptr);
    // The plate's bed slab nozzles (Print::plate_bed_slab_nozzles()) this object's ladders were last planned with.
    std::vector<double>                          m_plate_bed_slab_nozzles_used;
    // Mixed first slab (review S5, S6): what compute_adaptive_merge_groups() left for make_perimeters() to warn about. Bed
    // regions printing layer 0 below their nozzle's range with no bed slab (filament, nozzle), and regions whose lowest
    // layers a bed slab of another nozzle took (their filaments).
    std::vector<std::pair<unsigned int, double>> m_bed_slab_thin_first_layers;
    std::vector<unsigned int>                    m_bed_slab_covered_filaments;
    // Parts whose walls and other lines print with two nozzle sizes, where the wall nozzle prints layers thinner than it
    // can lay well because the finer nozzle holds the slabs down (filaments 1-based).
    struct ThinSharedLayers { unsigned int filament; double nozzle; unsigned int finer_filament; double finer_nozzle; };
    std::vector<ThinSharedLayers>                m_thin_shared_layers;
    // The footprints of the bed slabs, kept from the bed up to layer `top_idx`. apply_bed_slab_claims() gives each to its
    // region's slices on those layers and takes it from the others': after planning, and again whenever the slices are
    // restored from the raw ones for the fills alone.
    struct BedSlabClaim { size_t region_id; size_t top_idx; ExPolygons area; };
    std::vector<BedSlabClaim>                    m_bed_slab_claims;
    void apply_bed_slab_claims();
    // The fill half of the merge: lifts each merge span's fill onto its group top at the merged height and drops
    // the swallowed steps' fill. Runs at the end of prepare_infill(), before combine_infill().
    void combine_adaptive_infill();
    void prepare_infill();
    void infill();
    // Raises SlicingEmptyFirstLayer on this object when the first layer of `layers_src` (this object,
    // or the object it shares its layers with) has slices but no extrusions. Needs posInfill started.
    void warn_if_first_layer_prints_nothing(const PrintObject &layers_src);
    void ironing();
    // ZAA (Z contouring), posContouring: runs after ironing, before path simplification.
    void contour_z();
    void generate_support_material();
    void estimate_curled_extrusions();
    void simplify_extrusion_path();

    void slice_volumes();
    //BBS
    ExPolygons _shrink_contour_holes(double contour_delta, double hole_delta, const ExPolygons& polys) const;
    // BBS
    void detect_overhangs_for_lift();
    // Dual-nozzle: per extruder, the 0-based filaments this object prints somewhere that extruder cannot
    // reach (its unprintable strip of the bed, or above its own height limit). Needs the sliced layers.
    // Fed to the filament grouping so an automatic grouping never sends such a filament to that nozzle.
    std::vector<std::set<int>> detect_extruder_geometric_unprintables() const;
    void clear_overhangs_for_lift();

   void _transform_hole_to_polyholes();

    // Ultra (over-support walls): fill / drop m_over_support_below around the perimeter pass.
    void build_over_support_below();
    void clear_over_support_below();

    // Painted insets (PaintedInset.cpp). make: cuts the painted pockets into the layer outlines, before the resin wells. warn: the
    // object's one line about them, in posEstimateCurledExtrusions.
    void find_inset_paint();
    void make_painted_insets();
    // Between the two, before the layers are split by colour: what is painted on the floors the insets will have, if anything. Decides how
    // deep they go.
    std::unique_ptr<PaintedInset::SunkColour> find_sunk_colour();
    void warn_painted_insets();
    // Resin wells (ResinWells.cpp). make: the end of the slicing step, cuts pockets into the layer outlines or adds a wall to
    // them and notes the wells on the layers. warn: the object's one line about them, in posEstimateCurledExtrusions. solidify: the
    // floors, at the end of shell discovery.
    void make_resin_wells();
    void warn_resin_wells();
    void solidify_resin_well_floors();
    // "No top layers" paint (NoTopLayers.cpp). make: the masks of the layers, at the end of the slicing step. warn: the object's one line
    // about it, in posDetectOverhangsForLift.
    void make_open_tops();
    void warn_no_top_layers();

    // Has any support (not counting the raft).
    void detect_surfaces_type();
    void process_external_surfaces();
    void discover_vertical_shells();
    void prepare_under_top_infill();
    void prepare_light_wall_bands();
    void bridge_over_infill();
    void clip_fill_surfaces();
    void discover_horizontal_shells();
    void combine_infill();
    void _generate_support_material();
    FillAdaptive::RegionOctrees prepare_adaptive_infill_data(
        const std::vector<std::pair<const Surface*, const Layer*>>& surfaces_w_layer) const;
    FillLightning::GeneratorPtr prepare_lightning_infill_data();
    // EdgeSlicer: PrintRegion::sparse_infill_width() of each region with adaptive cubic, support cubic or lightning infill, else 0.
    std::vector<double>         sparse_infill_layout_widths() const;
    AdaptiveInfillFields prepare_adaptive_infill_fields() const;

    // BBS
    SupportNecessaryType is_support_necessary();

    // XYZ in scaled coordinates
    Vec3crd									m_size;
    double                                  m_max_z;
    PrintObjectConfig                       m_config;
    // Translation in Z + Rotation + Scaling / Mirroring.
    Transform3d                             m_trafo = Transform3d::Identity();
    // Slic3r::Point objects in scaled G-code coordinates
    std::vector<PrintInstance>              m_instances;
    // The mesh is being centered before thrown to Clipper, so that the Clipper's fixed coordinates require less bits.
    // This is the adjustment of the  the Object's coordinate system towards PrintObject's coordinate system.
    Point                                   m_center_offset;

    // Object split into layer ranges and regions with their associated configurations.
    // Shared among PrintObjects created for the same ModelObject.
    PrintObjectRegions                     *m_shared_regions { nullptr };

    SlicingParameters                       m_slicing_params;
    LayerPtrs                               m_layers;
    SupportLayerPtrs                        m_support_layers;
    std::vector<LocalZInterval>             m_local_z_intervals;
    std::vector<SubLayerPlan>               m_local_z_sublayer_plan;
    // The slice-time Local-Z plan, kept while adapt_local_z_ratio_plan_to_merge_bands() has replaced it.
    std::unique_ptr<std::pair<std::vector<LocalZInterval>, std::vector<SubLayerPlan>>> m_local_z_plan_before_merge;
    // EdgeSlicer, curved tops: see curved_tops_clipped().
    bool                                    m_curved_tops_clipped { false };
    // EdgeSlicer, thin feature notice: written by make_perimeters() after its parallel loop.
    ThinFeatureSummary                      m_thin_feature_summary;
    ResinWellsSummary                       m_resin_wells;
    PaintedInsetSummary                     m_painted_insets;
    // From find_inset_paint(): whether the inset paint is more than specks, and the patches for make_painted_insets().
    bool                                    m_inset_paint_counts { true };
    std::shared_ptr<const std::vector<PaintedInset::Patch>> m_inset_patches;
    // From find_sunk_colour() for make_painted_insets(), none without colour paint.
    std::shared_ptr<const PaintedInset::DepthChoice>        m_inset_depths;
    // Only while find_painted_inset_pockets() runs.
    PaintedInset::Pockets                  *m_inset_pockets { nullptr };
    // The floors of the painted insets, with the layer each is the top of. For make_resin_wells().
    std::vector<std::pair<size_t, ExPolygons>> m_painted_inset_floors;
    NoTopLayersSummary                      m_no_top_layers;
    // The level areas behind Layer::open_tops, one by one.
    std::vector<NoTopLayers::Area>          m_open_top_areas;
    std::string                             m_curved_tops_guard_inputs;
    // BBS
    std::shared_ptr<TreeSupportData>        m_tree_support_preview_cache;

    // this is set to true when LayerRegion->slices is split in top/internal/bottom
    // so that next call to make_perimeters() performs a union() before computing loops
    bool                    				m_typed_slices = false;

    // Ultra (over-support walls): per-layer "there is support under here", alive only for the
    // duration of the perimeter pass (built at the top of make_perimeters, dropped at its end).
    // Empty vector = the feature stands down and no wall is reclassified.
    std::vector<Polygons>                   m_over_support_below;
    coord_t                                 m_over_support_bridgeable = 0;

    FillAdaptive::RegionOctrees             m_adaptive_fill_octrees;
    std::vector<BoundingBox>                m_separated_body_bboxes;
    FillLightning::GeneratorPtr m_lightning_generator;
    // EdgeSlicer, light wall protection: light_wall_band_depths(), resolved by Print::apply(). Empty without a band.
    std::vector<double>                     m_light_wall_band_depths;
    // EdgeSlicer: sparse_infill_layout_widths() when the octrees and the lightning trees were built.
    std::vector<double>                     m_sparse_infill_layout_widths;
    AdaptiveInfillFields m_adaptive_infill_fields;

    std::vector < VolumeSlices >            firstLayerObjSliceByVolume;
    std::vector<groupedVolumeSlices>        firstLayerObjSliceByGroups;

    // BBS: per object skirt
    ExtrusionEntityCollection               m_skirt;

    PrintObject*                            m_shared_object{ nullptr };
    // Modifier support groups (PR 3): see set_support_group_modifiers_with_interface().
    std::vector<const ModelVolume*>         m_support_group_modifiers_with_interface;
    bool                                    m_support_group_modifiers_checked { false };
    // The fin walls' plan, held only while posSupportMaterial runs (fin_wall_plan()).
    std::shared_ptr<const fins::WallPlan>   m_fin_wall_plan;
    // The support fins' plan, kept from its first use until posSupportMaterial ends (fin_step_plan()).
    mutable std::shared_ptr<const fins::FinStepPlan> m_fin_step_plan;
    bool                                    m_fin_step_open { false };
    // Brim fins' first-layer footprint (brim_fin_foot()), written by the support step.
    ExPolygons                              m_brim_fin_foot;

    
    // SoftFever
    //
    // object id, assigned in print order by GCode::assign_object_and_instance_ids(). Default to 0:
    // it used to be left uninitialised, and the `; printing object <name> id:<N>` labels then
    // printed whatever the heap happened to hold, which differed between two runs of one binary.
    size_t               m_id{0};
    void apply_conical_overhang();

 public:
    //BBS: When printing multi-material objects, this settings will make slicer to clip the overlapping object parts one by the other.
    //(2nd part will be clipped by the 1st, 3rd part will be clipped by the 1st and 2nd etc).
    // This was a per-object setting and now we default enable it.
    static bool clip_multipart_objects;
    static bool infill_only_where_needed;
};

struct FakeWipeTower
{
    // generate fake extrusion
    Vec2f pos;
    float width;
    float height;
    float layer_height;
    float depth;
    std::vector<std::pair<float, float>> z_and_depth_pairs;
    float brim_width;
    float rotation_angle { 0.f };
    float cone_angle;
    Vec2d plate_origin;
    std::map<float, Polylines> outer_wall;
    // Walls outer_wall does not hold, for the conflict check: every printed wall and
    // brim loop of a Type 2 tower, or of a Type 1 tower without ribs. Empty for a Type 1 tower with ribs, which has them in outer_wall.
    std::map<float, Polylines> conflict_wall;

    void set_fake_extrusion_data(Vec2f p, float w, float h, float lh, float d, float bd, Vec2d o)
    {
        pos          = p;
        width        = w;
        height       = h;
        layer_height = lh;
        depth        = d;
        brim_width   = bd;
        plate_origin = o;
    }
    void set_fake_extrusion_data(const Vec2f& p, float w, float h, float lh, float d, const std::vector<std::pair<float, float>>& zad, float bd, float ra, float ca, const Vec2d& o)
    {
        pos = p;
        width = w;
        height = h;
        layer_height = lh;
        depth = d;
        z_and_depth_pairs = zad;
        brim_width = bd;
        rotation_angle = ra;
        cone_angle = ca;
        plate_origin = o;
    }
    void set_pos(Vec2f p) { pos = p; }
    void set_pos_and_rotation(const Vec2f& p, float rotation) { pos = p; rotation_angle = rotation; }

    std::vector<ExtrusionPaths> getFakeExtrusionPathsFromWipeTower() const
    {
        int   d         = scale_(depth);
        int   w         = scale_(width);
        int   bd        = scale_(brim_width);
        Point minCorner = {scale_(pos.x()), scale_(pos.y())};
        Point maxCorner = {minCorner.x() + w, minCorner.y() + d};

        std::vector<ExtrusionPaths> paths;
        for (float h = 0.f; h < height; h += layer_height) {
            ExtrusionPath path(ExtrusionRole::erWipeTower, 0.0, 0.0, layer_height);
            path.polyline = {minCorner, {maxCorner.x(), minCorner.y()}, maxCorner, {minCorner.x(), maxCorner.y()}, minCorner};
            paths.push_back({path});

            if (h == 0.f) { // add brim
                ExtrusionPath fakeBrim(ExtrusionRole::erBrim, 0.0, 0.0, layer_height);
                Point         wtbminCorner = {minCorner - Point{bd, bd}};
                Point         wtbmaxCorner = {maxCorner + Point{bd, bd}};
                fakeBrim.polyline          = {wtbminCorner, {wtbmaxCorner.x(), wtbminCorner.y()}, wtbmaxCorner, {wtbminCorner.x(), wtbmaxCorner.y()}, wtbminCorner};
                paths.back().push_back(fakeBrim);
            }
        }
        return paths;
    }

    std::vector<ExtrusionPaths> getFakeExtrusionPathsFromWipeTower2() const
    {
        float h = height;
        float lh = layer_height;
        int   d = scale_(depth);
        int   w = scale_(width);
        int   bd = scale_(brim_width);
        Point minCorner = { -bd, -bd };
        Point maxCorner = { minCorner.x() + w + bd, minCorner.y() + d + bd };

        const auto [cone_base_R, cone_scale_x] = WipeTower2::get_wipe_tower_cone_base(width, height, depth, cone_angle);

        std::vector<ExtrusionPaths> paths;
        for (float hh = 0.f; hh < h; hh += lh) {
            
            if (hh != 0.f) {
                // The wipe tower may be getting smaller. Find the depth for this layer.
                size_t i = 0;
                for (i=0; i<z_and_depth_pairs.size()-1; ++i)
                    if (hh >= z_and_depth_pairs[i].first && hh < z_and_depth_pairs[i+1].first)
                        break;
                d = scale_(z_and_depth_pairs[i].second);
                minCorner = {0.f, -d/2 + scale_(z_and_depth_pairs.front().second/2.f)};
                maxCorner = { minCorner.x() + w, minCorner.y() + d };
            }


            ExtrusionPath path(ExtrusionRole::erWipeTower, 0.0, 0.0, lh);
            path.polyline = { minCorner, {maxCorner.x(), minCorner.y()}, maxCorner, {minCorner.x(), maxCorner.y()}, minCorner };
            paths.push_back({ path });

            // We added the border, now add several parallel lines so we can detect an object that is fully inside the tower.
            // For now, simply use fixed spacing of 3mm.
            for (coord_t y=minCorner.y()+scale_(3.); y<maxCorner.y(); y+=scale_(3.)) {
                path.polyline = { {minCorner.x(), y}, {maxCorner.x(), y} };
                paths.back().emplace_back(path);
            }

            // And of course the stabilization cone and its base...
            if (cone_base_R > 0.) {
                path.polyline.clear();
                double r = cone_base_R * (1 - hh/height);
                for (double alpha=0; alpha<2.01*M_PI; alpha+=2*M_PI/20.)
                    path.polyline.points.emplace_back(Point::new_scale(width/2. + r * std::cos(alpha)/cone_scale_x, depth/2. + r * std::sin(alpha)));
                paths.back().emplace_back(path);
                if (hh == 0.f) { // Cone brim.
                    for (float bw=brim_width; bw>0.f; bw-=3.f) {
                        path.polyline.clear();
                        for (double alpha=0; alpha<2.01*M_PI; alpha+=2*M_PI/20.) // see load_wipe_tower_preview, where the same is a bit clearer
                            path.polyline.points.emplace_back(Point::new_scale(
                                width/2. + cone_base_R * std::cos(alpha)/cone_scale_x * (1. + cone_scale_x*bw/cone_base_R),
                                depth/2. + cone_base_R * std::sin(alpha) * (1. + bw/cone_base_R))
                            );
                        paths.back().emplace_back(path);
                    }
                }
            }

            // Only the first layer has brim.
            if (hh == 0.f) {
                minCorner = minCorner + Point(bd, bd);
                maxCorner = maxCorner - Point(bd, bd);
            }
        }

        // Rotate and translate the tower into the final position.
        for (ExtrusionPaths& ps : paths) {
            for (ExtrusionPath& p : ps) {
                p.polyline.rotate(Geometry::deg2rad(rotation_angle));
                p.polyline.translate(scale_(pos.x()), scale_(pos.y()));
            }
        }

        return paths;
    }

    ExtrusionLayers getTrueExtrusionLayersFromWipeTower() const;
};

struct WipeTowerData
{
    // Following section will be consumed by the GCodeGenerator.
    // Tool ordering of a non-sequential print has to be known to calculate the wipe tower.
    // Cache it here, so it does not need to be recalculated during the G-code generation.
    ToolOrdering                                         &tool_ordering;
    // Cache of tool changes per print layer.
    std::unique_ptr<std::vector<WipeTower::ToolChangeResult>> priming;
    std::vector<std::vector<WipeTower::ToolChangeResult>> tool_changes;
    std::vector<std::vector<WipeTower::ToolChangeResult>> local_z_tool_changes;
    std::unique_ptr<WipeTower::ToolChangeResult>          final_purge;
    // Two TCRs generated in _make_wipe_tower: drop+ramming, and unload at object-top with
    // ramming suppressed. select_final_purge_variant() copies one into final_purge using a
    // fresh clearance check. #189 reads final_purge / final_purge_drop, which remain the
    // currently selected pair.
    std::unique_ptr<WipeTower::ToolChangeResult>          final_purge_on_tower;
    std::unique_ptr<WipeTower::ToolChangeResult>          final_purge_no_drop;
    // True when the selected final purge is the on-tower (drop + ramming) variant.
    // Recomputed on every process() and again just before G-code export.
    bool                                                  final_purge_drop { false };
    bool                                                  final_purge_will_ram { false };
    coordf_t                                              final_purge_last_z { 0 };
    coordf_t                                              final_purge_layer_height { 0 };
    // Edge (tests/design_tower_only_flush.md): this tower took the filament-change flush (flush_into_prime_tower).
    bool                                                  flush_into_tower { false };
    // Some flush was cut by what its tool_ordering marked to take it in the print (flush into infill, objects, support).
    bool                                                  flush_into_print { false };
    std::vector<float>                                    used_filament;
    int                                                   number_of_toolchanges;

    // Depth of the wipe tower to pass to GLCanvas3D for exact bounding box:
    float                                                 depth;
    // Effective width (a rib wall squares the tower): the estimate until generation, then the
    // generated width, so it never disagrees with depth.
    float                                                 width;
    std::vector<std::pair<float, float>>                  z_and_depth_pairs;
    std::vector<std::vector<WipeTower::box_coordinates>>  local_z_reserve_boxes;
    float                                                 brim_width;
    float                                                 height;
    // First-layer outline of the generated tower (brim included), used as the generation-time
    // backstop so a brim that grew over exclusion or off the bed cannot write G-code.
    struct WipeTowerMeshData
    {
        Polygon bottom;
    };
    std::optional<WipeTowerMeshData>                      wipe_tower_mesh_data;
    // The outermost line the tower has on the bed (its last brim loop, or its wall without a brim), in the tower's frame.
    // The object brims end at it.
    Polyline                                              bed_outline;
    // The tower-only layers of a per-object prime tower (a tower layer that prints neither object nor support, between
    // the raft and the object), sorted by print_z. They belong to this tower alone: GCode::collect_layers_to_print(object,
    // warn, tower) merges them into that copy's layers only. The plate tower leaves this empty and inserts its
    // tower-only layers into the first object's support layers, as before. Owned here, freed by clear().
    SupportLayerPtrs                                      virtual_support_layers;

    void construct_mesh(float width, float depth, float height, float brim_width, bool is_rib_wipe_tower, float rib_width, float rib_length, bool fillet_wall, float cone_angle = 0.f);

    ~WipeTowerData() { clear_virtual_support_layers(); }

    void clear_virtual_support_layers() {
        for (SupportLayer *layer : virtual_support_layers)
            PrintObject::delete_detached_support_layer(layer);
        virtual_support_layers.clear();
    }

    void clear() {
        clear_virtual_support_layers();
        priming.reset(nullptr);
        tool_changes.clear();
        local_z_tool_changes.clear();
        final_purge.reset(nullptr);
        final_purge_on_tower.reset(nullptr);
        final_purge_no_drop.reset(nullptr);
        final_purge_drop = false;
        final_purge_will_ram = false;
        final_purge_last_z = 0;
        final_purge_layer_height = 0;
        flush_into_tower = false;
        flush_into_print = false;
        used_filament.clear();
        number_of_toolchanges = -1;
        depth = 0.f;
        width = 0.f;
        height = 0.f;
        local_z_reserve_boxes.clear();
        brim_width = 0.f;
        wipe_tower_mesh_data.reset();
        bed_outline.clear();
    }

private:
	// Only allow the WipeTowerData to be instantiated internally by Print, 
	// as this WipeTowerData shares reference to Print::m_tool_ordering.
	friend class Print;
	friend struct WipeTowerDataTestAccess;
	WipeTowerData(ToolOrdering &tool_ordering) : tool_ordering(tool_ordering) { clear(); }
	WipeTowerData(const WipeTowerData & /* rhs */) = delete;
	WipeTowerData &operator=(const WipeTowerData & /* rhs */) = delete;
};

struct PrintStatistics
{
    PrintStatistics() { clear(); }
    std::string                     estimated_normal_print_time;
    std::string                     estimated_silent_print_time;
    double                          total_used_filament;
    double                          total_extruded_volume;
    double                          total_cost;
    int                             total_toolchanges;
    double                          total_weight;
    double                          total_wipe_tower_cost;
    double                          total_wipe_tower_filament;
    unsigned int                    initial_tool;
    std::map<size_t, double>        filament_stats;

    // Config with the filled in print statistics.
    DynamicConfig           config() const;
    // Config with the statistics keys populated with placeholder strings.
    static DynamicConfig    placeholders();
    // Replace the print statistics placeholders in the path.
    std::string             finalize_output_path(const std::string &path_in) const;

    void clear() {
        total_used_filament    = 0.;
        total_extruded_volume  = 0.;
        total_cost             = 0.;
        total_toolchanges      = 0;
        total_weight           = 0.;
        total_wipe_tower_cost  = 0.;
        total_wipe_tower_filament = 0.;
        initial_tool           = 0;
        filament_stats.clear();
    }
    static const std::string FilamentUsedG;
    static const std::string FilamentUsedGMask;
    static const std::string TotalFilamentUsedG;
    static const std::string TotalFilamentUsedGMask;
    static const std::string TotalFilamentUsedGValueMask;
    static const std::string FilamentUsedCm3;
    static const std::string FilamentUsedCm3Mask;
    static const std::string FilamentUsedMm;
    static const std::string FilamentUsedMmMask;
    static const std::string FilamentCost;
    static const std::string FilamentCostMask;
    static const std::string TotalFilamentCost;
    static const std::string TotalFilamentCostMask;
    static const std::string TotalFilamentCostValueMask;
    static const std::string TotalFilamentUsedWipeTower;
    static const std::string TotalFilamentUsedWipeTowerValueMask;
    
};

typedef std::vector<PrintObject*>       PrintObjectPtrs;
typedef std::vector<const PrintObject*> ConstPrintObjectPtrs;
class ConstPrintObjectPtrsAdaptor : public ConstVectorOfPtrsAdaptor<PrintObject> {
    friend Print;
    ConstPrintObjectPtrsAdaptor(const PrintObjectPtrs *data) : ConstVectorOfPtrsAdaptor<PrintObject>(data) {}
};

typedef std::vector<PrintRegion*>       PrintRegionPtrs;
/*
typedef std::vector<const PrintRegion*> ConstPrintRegionPtrs;
class ConstPrintRegionPtrsAdaptor : public ConstVectorOfPtrsAdaptor<PrintRegion> {
    friend Print;
    ConstPrintRegionPtrsAdaptor(const PrintRegionPtrs *data) : ConstVectorOfPtrsAdaptor<PrintRegion>(data) {}
};
*/

enum FilamentTempType {
    HighTemp=0,
    LowTemp,
    HighLowCompatible,
    Undefine
};

// EdgeSlicer: support interface temperature (support_interface_nozzle_temperature, an object setting).
// The temperature belongs to the filament for the whole plate: a filament that prints nothing but
// support (interface and possibly support body) prints at the set temperature on every layer, the first
// one included (owner decisions D3/D4, 2026-11-14). Every reader of the filament's temperature (tool
// change heat-up and pre-heat, prime tower, ooze/standby, the layer 1 -> 2 switch, placeholders such as
// temperature[] / first_layer_temperature[], the estimator) then sees one value, so no extra waits or
// mid-layer reheats are introduced. A filament that also prints part of a model keeps its own
// temperatures (ignored, with a warning).
struct SupportInterfaceTemperatures
{
    enum class Ignored { NoInterfaceFilament, FilamentMatching, PrintsModel, Conflict };
    struct IgnoredEntry
    {
        Ignored      reason;
        int          filament;    // 0-based, -1 when there is none
        int          temperature; // the value that was not used
        std::string  object;      // object name
        bool operator==(const IgnoredEntry &rhs) const
        {
            return reason == rhs.reason && filament == rhs.filament && temperature == rhs.temperature && object == rhs.object;
        }
    };
    // Filament (0-based) -> nozzle temperature it prints at.
    std::map<unsigned int, int> temperatures;
    std::vector<IgnoredEntry>   ignored;

    bool empty() const { return temperatures.empty() && ignored.empty(); }
    bool operator==(const SupportInterfaceTemperatures &rhs) const { return temperatures == rhs.temperatures && ignored == rhs.ignored; }
    bool operator!=(const SupportInterfaceTemperatures &rhs) const { return !(*this == rhs); }
};

// Writes `temperatures` into nozzle_temperature and nozzle_temperature_initial_layer of `config` at each
// filament's flow-variant slot (the one get_value_at(config, ..., Filament, id) reads).
void apply_support_interface_temperatures(ConfigBase &config, const std::map<unsigned int, int> &temperatures);

// Print by object (per-object prime towers, PR 1): the plan Print::process makes for a plate printed by object, so the
// G-code export and later the per-object prime towers read one result.
// - blocks: one per printed copy, in print order (sort_object_instances_by_model_order), from the first copy that
//   prints anything. Each copy's tool ordering is chained from the previous block's last filament, exactly as the
//   export's per-instance loop chains it.
// - orderings: the tool orderings those blocks print with, one per (object, first filament asked for).
// - nozzle_status_before: what every nozzle last held when the block starts (the start G-code's load is the first
//   block's first filament). Plan data only so far: nothing reads it yet.
struct ByObjectBlock
{
    const PrintInstance                   *instance        = nullptr;
    // The export builds a new ordering for this copy (another object, or the previous one does not start with the
    // filament the nozzle holds); otherwise it keeps printing with the previous block's.
    bool                                   rebuilt         = false;
    // The first filament the new ordering was asked to start with (the previous block's last filament).
    unsigned int                           chained_from    = (unsigned int) -1;
    // Index into ByObjectPlan::orderings; -1 when the copy prints nothing and the export skips it.
    int                                    ordering        = -1;
    unsigned int                           first_extruder  = (unsigned int) -1;
    unsigned int                           last_extruder   = (unsigned int) -1;
    // The filament loaded when the block's first layer starts: the start G-code's for the first block (which gets no
    // tool change before it, though its ordering may start with another), else first_extruder. GCode::process_layer
    // starts each layer with the loaded filament, so a copy's prime tower plans from this one.
    unsigned int                           loaded_extruder = (unsigned int) -1;
    MultiNozzleUtils::NozzleStatusRecorder nozzle_status_before;
};

struct ByObjectPlan
{
    struct Ordering
    {
        const PrintObject *object         = nullptr;
        unsigned int       first_extruder = (unsigned int) -1;
        ToolOrdering       tool_ordering;
    };
    std::vector<Ordering>                  orderings;
    std::vector<ByObjectBlock>             blocks;
    // What every nozzle holds after the last block.
    MultiNozzleUtils::NozzleStatusRecorder nozzle_status_after;

    bool empty() const { return orderings.empty(); }
    void clear() { orderings.clear(); blocks.clear(); nozzle_status_after = MultiNozzleUtils::NozzleStatusRecorder(); }
    // The stored ToolOrdering(object, first_extruder), or null.
    const ToolOrdering *find(const PrintObject *object, unsigned int first_extruder) const
    {
        for (const Ordering &o : orderings)
            if (o.object == object && o.first_extruder == first_extruder)
                return &o.tool_ordering;
        return nullptr;
    }
};

// Per-object prime towers (PR 3 and PR 4 of tests/design_per_object_prime_towers.md): with prime_tower_per_object on a plate
// printed by object, every copy that changes filament gets its own tower beside it (Type 1 on Bambu Lab printers, Type 2
// on the U1, Voron and other WipeTower2 printers), printed inside that copy's block, up to the block's last tool change.
// - ObjectTowerPlan: where the towers go, decided from the model alone (the copies' outlines and an estimate of each
//   tower's size), so validate() before slicing, process() and the export see the same towers. At most
//   max_object_towers candidates, in model list order (object, then instance) among copies whose object uses more than
//   one filament; never print order, which itself depends on the towers.
// - ObjectWipeTower: a generated tower, one per towered copy. Owns the copy's tool ordering (the block's chained one from
//   the by-object plan, with the tower's own marks) and the tower data; the export prints the block with both.
struct ObjectTowerPlacement
{
    const PrintInstance *instance   = nullptr;
    // False when no position beside the copy is clear (the copy then prints without a tower).
    bool                 placed     = false;
    // The tower body's front left corner, plate coordinates (as wipe_tower_x / wipe_tower_y).
    Vec2d                pos        { 0., 0. };
    // The estimated first-layer outline at pos, brim included, in bed coordinates (plate origin added) and scaled, as
    // the instances' hulls in the sequential clearance check.
    Polygon              outline;
    double               width      = 0.;
    double               depth      = 0.;
    double               brim_width = 0.;
    // How far (mm) past the outline the skirt that goes round the tower reaches. 0: no skirt goes round it.
    double               skirt_reach = 0.;
    // PR 5 (GUI): the estimated height (the copy's), and the centre of the copy's bounding box in plate coordinates,
    // which the object's prime_tower_offset_x/y are measured from.
    double               height     = 0.;
    Vec2d                copy_center { 0., 0. };
    // The tower stands where the user dragged it (the object's prime_tower_offset_x/y).
    bool                 from_offset = false;
    // The object asks for a dragged position that is not clear (requested_pos, plate coordinates): the tower is placed
    // automatically instead, with a warning, and the GUI draws the dragged one red.
    bool                 offset_rejected = false;
    Vec2d                requested_pos { 0., 0. };
};

struct ObjectTowerPlan
{
    // Owner 2026-11-27: 4 (was 2 in phase 1). Nothing technical caps it lower: the GUI ids leave 64 slots per plate, and
    // the planner and the arrange (ModelArrange reserve_object_prime_tower) treat any number of units alike.
    static constexpr size_t max_object_towers = 4;
    // The candidates within the cap, in model list order, placed or not.
    std::vector<ObjectTowerPlacement> towers;
    // One line per copy printed without a tower the user asked for (over the cap, no room), or whose dragged tower is
    // not clear where it was put.
    std::vector<std::string>          warnings;

    const ObjectTowerPlacement *find(const PrintInstance *instance) const
    {
        for (const ObjectTowerPlacement &t : towers)
            if (t.instance == instance)
                return &t;
        return nullptr;
    }
};

// A prime tower as the path conflict check sees it. instance: the copy it prints for, nullptr for the plate's tower.
struct ConflictTower
{
    const FakeWipeTower *walls    = nullptr;
    const PrintInstance *instance = nullptr;
};

struct ObjectWipeTower
{
    const PrintInstance           *instance = nullptr;
    Vec2d                          pos { 0., 0. };
    std::unique_ptr<ToolOrdering>  tool_ordering;
    std::unique_ptr<WipeTowerData> data;
    // Its walls, for the path conflict check.
    FakeWipeTower                  walls {};
};

// The complete print tray with possibly multiple objects.
class Print : public PrintBaseWithState<PrintStep, psCount>
{
private: // Prevents erroneous use by other classes.
    typedef PrintBaseWithState<PrintStep, psCount> Inherited;
    // Bool indicates if supports of PrintObject are top-level contour.
    typedef std::pair<PrintObject *, bool>         PrintObjectInfo;

public:
    using SlicingPipelineHookFn = std::function<void(Print&, const PrintObject*, SlicingPipelineStepPlugin)>;
    // Cross-layer injection (mirrors ConfigBase::set_resolve_capability_fn): the GUI/plugin
    // layer registers a dispatcher; libslic3r stays free of any plugin/Python dependency.
    // Default is empty, so G-code is unchanged when no pipeline plugin is selected.
    // Thread safe: process() takes its own copy at the start of a run, so replacing or clearing
    // the dispatcher while a background slice runs never touches the function being called.
    static void set_slicing_pipeline_hook_fn(SlicingPipelineHookFn fn);
    // A copy of the dispatcher currently registered (empty when none).
    static SlicingPipelineHookFn slicing_pipeline_hook_fn();

    Print() = default;
	virtual ~Print() { this->clear(); }

	PrinterTechnology	technology() const noexcept override { return ptFFF; }

    // Methods, which change the state of Print / PrintObject / PrintRegion.
    // The following methods are synchronized with process() and export_gcode(),
    // so that process() and export_gcode() may be called from a background thread.
    // In case the following methods need to modify data processed by process() or export_gcode(),
    // a cancellation callback is executed to stop the background processing before the operation.
    void                clear() override;
    bool                empty() const override { return m_objects.empty(); }
    // List of existing PrintObject IDs, to remove notifications for non-existent IDs.
    std::vector<ObjectID> print_object_ids() const override;

    // On a printer whose two nozzles would cut a filament's parts differently also decides the automatic filament map.
    ApplyStatus         apply(const Model &model, DynamicPrintConfig config) override;

    void                process(long long *time_cost_with_cache = nullptr, bool use_cache = false) override;
    // Slices `object` and generates its walls (posSlice, posPerimeters) and nothing else, for tools that need an
    // object's perimeters without a full slice of the plate (Auto-paint seam, SeamPlacer::plan_object_seams()).
    // The other objects of the print are left unsliced. Throws CanceledException when canceled.
    void                process_perimeters_only(PrintObject &object);
    // Exports G-code into a file name based on the path_template, returns the file path of the generated G-code file.
    // If preview_data is not null, the preview_data is filled in for the G-code visualization (not used by the command line Slic3r).
    std::string         export_gcode(const std::string& path_template, GCodeProcessorResult* result, ThumbnailsGeneratorCallback thumbnail_cb = nullptr);
    //return 0 means successful
    int                 export_cached_data(const std::string& dir_path, bool with_space=false);
    int                 load_cached_data(const std::string& directory);

    // Ultra (dual-nozzle): the filament->nozzle grouping result, computed externally (GUI/CLI) before
    // process() for AMS-multi-nozzle machines (H2D/H2C/X2D). Null for classic single-/multi-extruder
    // machines (e.g. Snapmaker U1 toolchanger), which keep the existing per-extruder pipeline.
    // Ultra (H2C 3MF schema): does any object route its support (or support interface) to a
    // filament that the object body does not use, so the prime tower carries support material?
    // Ported from BambuStudio Print::support_material_on_wipe_tower.
    bool support_material_on_wipe_tower() const;
    // The brims the automatic filament map was steered by (ToolOrdering); none where the brims do not steer it.
    void set_brim_reach_demands(std::optional<std::vector<ReachDemand>> demands) { m_brim_reach_demands = std::move(demands); }
    void set_nozzle_group_result(const std::shared_ptr<MultiNozzleUtils::NozzleGroupResultBase> result) { m_nozzle_group_result = result; }
    const std::shared_ptr<MultiNozzleUtils::NozzleGroupResultBase> get_nozzle_group_result() const { return m_nozzle_group_result; }
    std::shared_ptr<MultiNozzleUtils::LayeredNozzleGroupResult> get_layered_nozzle_group_result() const {
        return std::dynamic_pointer_cast<MultiNozzleUtils::LayeredNozzleGroupResult>(m_nozzle_group_result);
    }

    // Print by object: the per-copy plan process() made (ByObjectPlan). Empty for a plate printed by layer.
    const ByObjectPlan &by_object_plan() const { return m_by_object_plan; }
    // ToolOrdering(object, first_extruder) for the G-code export of a by-object plate: the stored one when process()
    // planned it, otherwise built here (counted in by_object_plan_misses() and logged).
    ToolOrdering        by_object_tool_ordering(const PrintObject &object, unsigned int first_extruder) const;
    size_t              by_object_plan_misses() const { return m_by_object_plan_misses; }

    // Ultra (dual-nozzle): inputs to the filament->nozzle grouping compute. In BBS these are populated by
    // GUI slice-prep; this fork does not populate them yet (stubbed-input grouping), so the getters return
    // empty and the grouper treats every filament as reachable on every nozzle. Setters exist so a later
    // input-population pass can fill them without touching the grouping code.
    const std::vector<std::vector<DynamicPrintConfig>>& get_extruder_filament_info() const { return m_extruder_filament_info; }
    // Two-phase (upstream Orca #17195): the setter only stashes the payload; the next apply() installs it and
    // invalidates the grouping steps when the loaded filaments actually changed.
    void set_extruder_filament_info(const std::vector<std::vector<DynamicPrintConfig>>& filament_info)
    {
        m_pending_extruder_filament_info = filament_info;
        m_extruder_filament_info_pending = true;
    }
    // Edge: Plater sets the live AMS inventory in restart_background_process(), after apply(). This installs
    // a pending payload there, the way apply() would. True when the grouping steps were taken back.
    bool install_pending_extruder_filament_info();
    // Flow variants PR 1: on a mixed-drive grouping machine (X2D) the printer's per-variant retraction values follow
    // the filament map the grouping computed (ToolOrdering): each filament reads its extruder's slot, then its own
    // filament overrides. True when a value changed. A no-op on every other printer.
    bool realign_printer_variants_to_filament_map(const std::vector<int> &filament_map);
    // Once the filaments are grouped (and filament_map written): each filament slices the flow type of the nozzle it was put on
    // (BambuFlowSupport::apply_filament_volume_types_from_map), and what apply() worked out from the types of the settings
    // follows: the filaments' retraction overrides and the slots of the rack's own processes. Every other value packed per flow
    // type is read through filament_volume_type when it is needed. True when a type changed.
    bool follow_nozzle_flow_types(const MultiNozzleUtils::LayeredNozzleGroupResult &grouping);
    std::unordered_map<int, std::unordered_map<int, double>> get_filament_print_time() const { return m_filament_print_time; }
    void set_filament_print_time(const std::unordered_map<int, std::unordered_map<int, double>>& v) { m_filament_print_time = v; }
    const std::vector<std::set<int>>& get_geometric_unprintable_filaments() const { return m_geometric_unprintable_filaments; }
    void set_geometric_unprintable_filaments(const std::vector<std::set<int>>& v) { m_geometric_unprintable_filaments = v; }
    // Computed on demand: usage type is config-derived (real); physical/flow unprintables are stubbed empty
    // (the config subsystem they need is not ported).
    std::vector<FilamentUsageType> get_filament_usage_type() const;
    // EdgeSlicer: support interface temperatures, resolved at the end of apply() (see SupportInterfaceTemperatures).
    const SupportInterfaceTemperatures &support_interface_temperatures() const { return m_support_interface_temperatures; }
    SupportInterfaceTemperatures        resolve_support_interface_temperatures() const;
    // Object filament overrides PR 5: the objects' nozzle temperature deltas, resolved at the end of apply() after the
    // support interface temperatures (see ObjectTemperatureDeltas), and in process() once more with the filaments that
    // print the objects' free support.
    const ObjectTemperatureDeltas &object_temperature_deltas() const { return m_printed_temperature_deltas; }
    // `borrowed`: per object, the filaments of other objects its support prints with (borrowed_support_filaments()).
    ObjectTemperatureDeltas        resolve_object_temperature_deltas(const std::vector<std::set<unsigned int>> &borrowed = {}) const;
    // The filaments `object` prints with by its settings (0-based): its model filaments, its support and interface filaments,
    // its brim filament.
    std::set<unsigned int>         object_filaments_for_temperature(const PrintObject &object) const;
    // The filaments not among those that print `object`'s free support, by the tool ordering made last.
    const std::set<unsigned int>  &borrowed_support_filaments(const PrintObject &object) const;
    // config() with the support interface temperatures and the plate-wide object temperature deltas (PR 5, case A)
    // written in; config() itself when there are none. `storage` holds the copy.
    const PrintConfig &config_with_interface_temperatures(PrintConfig &storage) const;
    // The same with the temperatures `object` prints at in its own block (print by object, case B): for its prime tower.
    // Null: the plate's.
    const PrintConfig &config_with_object_temperatures(PrintConfig &storage, const PrintObject *object) const;
    std::vector<std::set<int>> get_physical_unprintable_filaments(const std::vector<unsigned int>& used_filaments) const;
    std::map<int, std::set<NozzleVolumeType>> get_filament_unprintable_flow(const std::vector<unsigned int>& used_filaments) const;

    // Dual-nozzle (H2D / H2C / X2D): what each nozzle reaches, in plate-local coordinates like printable_area.
    // Empty (single-nozzle result) on single-nozzle machines and on the Snapmaker U1, which declare no
    // extruder_printable_area. See ExtruderAreas.hpp.
    ExtruderAreas         get_extruder_areas() const;
    // A printer whose filaments keep their own tool (Sovol M1D): two nozzles or more, no shared nozzle, no filament grouping.
    // Which tool prints a filament is then known from the settings, before slicing.
    bool                  has_fixed_tools() const;
    // The 0-based tool that prints a 0-based filament on such a printer, -1 on every other. Copy and Mirror print with the
    // left head.
    int                   fixed_tool_of_filament(unsigned int filament) const;
    // What each tool of such a printer may print, plate-local: get_extruder_areas(), in Copy / Mirror less the part of the
    // bed the mode keeps free for the copy. No areas when every tool reaches the same, and on every other printer.
    ExtruderAreas         fixed_tool_areas() const;
    std::vector<Polygons> get_extruder_printable_polygons() const;
    std::vector<Polygons> get_extruder_unprintable_polygons() const;

    // Ultra (Phase 10): AMS-aware grouping inputs carried OUTSIDE the print config. The per-nozzle AMS slot
    // budget (extruder_ams_count "cap#numBanks" per nozzle) and the "force match mode" flag are set from the
    // connected printer's AMS before slicing. Kept as Print members (not config keys) because
    // extruder_ams_count / filament_map_mode are config the fragile Bambu web device view reads, and writing
    // grouping values into them nulls its connected machine (breaks the print menu). The grouping reads these
    // members instead. Empty/false -> grouping uses its config default (flush).
    const std::vector<std::string>& get_ultra_ams_count() const { return m_ultra_ams_count; }
    void set_ultra_ams_count(const std::vector<std::string>& v) { m_ultra_ams_count = v; }
    bool get_ultra_force_match_mode() const { return m_ultra_force_match_mode; }
    void set_ultra_force_match_mode(bool v) { m_ultra_force_match_mode = v; }

    // The slice's grouping (ToolOrdering, dual-nozzle Bambu) rewrites the Print's filament_map with the
    // map it computed. On a rack printer (H2C) that map can differ from the plate's manual map for
    // filaments the plate does not use, and comparing the next apply()'s unchanged manual map with it
    // invalidated the finished slice (Print plate on the H2C, 2026-09-23). True when the incoming map is
    // the same input the current map was computed from, i.e. nothing changed and the sliced map stays.
    static bool keep_sliced_filament_map(const std::vector<int> &incoming, const std::vector<int> &sliced_input,
                                         const std::vector<int> &current)
    {
        return !sliced_input.empty() && incoming == sliced_input && incoming != current;
    }
    // The filament_map the settings asked for (the manual map of a hand-grouped plate), as opposed to
    // config().filament_map, which holds the grouping's result once a slice has run. Falls back to the
    // config value for a Print that was never applied a map.
    const std::vector<int>& filament_map_input() const
    {
        return m_filament_map_input.size() == m_config.filament_map.values.size() ? m_filament_map_input : m_config.filament_map.values;
    }
    // The automatic map of this plate was decided by apply(), before slicing, because the two nozzles would cut it
    // differently (automatic_map_before_cut()): the slice keeps it as it keeps a manual map. filament_map_input() is it.
    bool                    filament_map_decided() const { return m_filament_map_decided; }
    // The map a by-object plate prints: a decided map as it is, else `map` with the filaments moved that the rack pins keep off
    // their nozzle (rack_pin_filament_map()). `map` itself without rack pins or when set by hand.
    std::vector<int>        rack_pin_map(const std::vector<int> &map) const;
    // Why the plate has no map its rack pins allow, or empty: a filament must stay on the rack, which another one's pin puts on
    // another nozzle size. Only by object with several objects: a plate printed by layer gets a warning about the two sizes.
    // `object`: one to move.
    std::string             rack_pin_conflict_error(const ModelObject **object = nullptr) const;
    // Print config keys that differed in the last apply(), empty when nothing did.
    const std::vector<std::string>& last_apply_changed_keys() const { return m_last_apply_changed_keys; }

    // methods for handling state
    bool                is_step_done(PrintStep step) const { return Inherited::is_step_done(step); }
    // Returns true if an object step is done on all objects and there's at least one object.
    bool                is_step_done(PrintObjectStep step) const;
    // Returns true if the last step was finished with success.
    bool                finished() const override { return this->is_step_done(psGCodeExport); }

    bool                has_infinite_skirt() const;
    bool                has_skirt() const;
    bool                has_brim() const;
    //BBS
    bool                has_auto_brim() const    {
        return std::any_of(m_objects.begin(), m_objects.end(), [](PrintObject* object) { return object->config().brim_type == btAutoBrim; });
    }

    // Returns an empty string if valid, otherwise returns an error message.
    StringObjectException validate(std::vector<StringObjectException> *warnings = nullptr, Polygons* collison_polygons = nullptr, std::vector<std::pair<Polygon, float>>* height_polygons = nullptr) const override;
    double              skirt_first_layer_height() const;
    Flow                brim_flow() const;
    // The line one object's brim is laid with: brim_flow(), or the line of its bed slab when it has a slab_brim_region().
    Flow                brim_flow(const PrintObject &object) const;
    // Mixed first slab, printing by object: an object that lies on the bed with slabs only prints nothing on its first
    // layers, and no other object's filament is loaded there to lay its brim (by layer, the first layer's filament does).
    // Its brim then goes down with the slab, from the bed up to the slab's top. The region that prints the slab, on the
    // slab's top layer; null for every other object, and with a brim filament of its own.
    const LayerRegion  *slab_brim_region(const PrintObject &object, double *slab_height = nullptr) const;
    Flow                skirt_flow() const;

    std::vector<unsigned int> object_extruders() const;
    std::vector<unsigned int> support_material_extruders() const;
    // include_brim_filaments: false leaves out a filament that only a chosen brim (brim_filament_id) uses.
    std::vector<unsigned int> extruders(bool conside_custom_gcode = false, bool include_brim_filaments = true) const;
    // Mixed-layer-height band merge. True when the plate prints with more than one nozzle diameter, and from
    // then on the band merge is automatic: there is deliberately no config flag and no UI toggle (Lance's
    // decision), so this detection is the only gate. BambuStudio's version also checked its
    // multi_nozzle_diameter_mode project key; that check is dropped here, as is the second clause that compared
    // used filaments against a separate layer-grid nozzle. Edge has no such nozzle:
    // adaptive_band_reference_nozzle() returns the smallest nonzero diameter over the list it is given, so
    // "some filament uses a nozzle larger than D" cannot be true of that list. See the definition for details.
    bool                uses_multiple_nozzle_diameters() const;
    // The band reference nozzle compute_adaptive_merge_groups() sizes every band against: the smallest nozzle
    // printing any object's gated walls on this plate. The support merge plan (SupportMergePlan.cpp) asks for it so
    // its ladders are the ones the walls stack on. 0 when nothing resolves. Defined in PrintObject.cpp.
    double              adaptive_merge_reference_nozzle() const;
    // Mixed first slab, re-review R2: the nozzles some object of the plate gives a bed slab, decided in process() before
    // any object plans its ladders, so every object (walls and support) runs one ladder per nozzle above that slab.
    const std::vector<double> &plate_bed_slab_nozzles() const { return m_plate_bed_slab_nozzles; }
    bool                plate_nozzle_has_bed_slab(double nozzle) const {
        return std::any_of(m_plate_bed_slab_nozzles.begin(), m_plate_bed_slab_nozzles.end(),
                           [nozzle](double n) { return std::abs(n - nozzle) < EPSILON; });
    }
    // Mixed nozzle sizes: the first layer Print::apply() raised because only bigger nozzles print on the bed
    // (mixed_plate_bed_first_layer()). Not raised() otherwise.
    const MixedPlateBedFirstLayer &mixed_bed_first_layer() const { return m_mixed_bed_first_layer; }
    // EdgeSlicer print modes (print_mode_support printers): the effective mode apply() resolved. Multi otherwise.
    const PrintModeState          &print_mode() const { return m_print_mode; }
    // The 0-based filament ids the plate prints with, from print regions and object configs only (never from the
    // model volumes, so it is safe inside the parallel slicing steps). Mixed virtual filaments are expanded to
    // their physical components. This plate-wide list feeds the mixed-diameter gate above; the band planner's
    // reference nozzle is collected from the object being planned, not from here.
    void                used_printing_filaments(std::vector<unsigned int> &filaments) const;
    // On-demand evaluation vs filament_hot_bed_nozzles.json (calls extruders(true) once internally).
    void                filament_rule_mismatch_flags(NozzleFilamentRuleMismatch& out_nozzle_mismatch,
                                                     bool& out_gesp,
                                                     bool& out_pei_not_pla,
                                                     bool& out_pei_tpu,
                                                     const PresetBundle* preset_bundle = nullptr) const;
    
    double              max_allowed_layer_height() const;
    bool                has_support_material() const;
    // Any object prints with the support filament (supports, a raft or side stabilizers).
    bool                uses_support_filament() const;
    // Make sure the background processing has no access to this model_object during this call!
    void                auto_assign_extruders(ModelObject* model_object) const;

    const PrintConfig&          config() const { return m_config; }
    const PrintObjectConfig&    default_object_config() const { return m_default_object_config; }
    const PrintRegionConfig& default_region_config() const { return m_default_region_config; }
    // Throws when resin wells are asked for and no object of the plate got one.
    void                     check_resin_wells() const;
    void                     check_painted_insets() const;
    const MixedFilamentManager& mixed_filament_manager() const { return m_mixed_filament_mgr; }
    MixedFilamentManager&       mixed_filament_manager()       { return m_mixed_filament_mgr; }
    ConstPrintObjectPtrsAdaptor objects() const { return ConstPrintObjectPtrsAdaptor(&m_objects); }
    PrintObject*                get_object(size_t idx) { return const_cast<PrintObject*>(m_objects[idx]); }
    const PrintObject*          get_object(size_t idx) const { return m_objects[idx]; }
    // PrintObject by its ObjectID, to be used to uniquely bind slicing warnings to their source PrintObjects
    // in the notification center.
    const PrintObject*          get_object(ObjectID object_id) const {
        auto it = std::find_if(m_objects.begin(), m_objects.end(),
            [object_id](const PrintObject *obj) { return obj->id() == object_id; });
        return (it == m_objects.end()) ? nullptr : *it;
    }
    // Orca: Old callers still expect object-keyed brim paths.
    std::map<ObjectID, ExtrusionEntityCollection>&
        get_brimMap() { return m_brimMap; }
    // Chameleon brim: brim runs whose nearest wall belongs to a different
    // extruder than the object's own, keyed by object then by extruder.
    // const: ToolOrdering (a non-friend) reads this after brim generation.
    const std::map<ObjectID, std::map<unsigned int, ExtrusionEntityCollection>>&
        get_brimMapByExtruder() const { return m_brimMapByExtruder; }

    // How many of PrintObject::copies() over all print objects are there?
    // If zero, then the print is empty and the print shall not be executed.
    unsigned int                num_object_instances() const;

    // For Perl bindings.
    PrintObjectPtrs&            objects_mutable() { return m_objects; }
    PrintRegionPtrs&            print_regions_mutable() { return m_print_regions; }
    std::vector<size_t>         layers_sorted_for_object(float start, float end, std::vector<LayerPtrs> &layers_of_objects, std::vector<BoundingBox> &boundingBox_for_objects, VecOfPoints& objects_instances_shift);
    struct SkirtBrimGroup {
        struct Brim {
            ExtrusionEntityCollection brim;
            std::vector<ObjectInstanceID> instances;
            // What the lines fill, in plate-grid coordinates; kept only where a nozzle may not reach all of a brim
            // (NozzleReach), for the export to cut it.
            ExPolygons                area;
        };

        ExtrusionEntityCollection skirt;
        std::vector<ObjectInstanceID> instances;
        // Brims stay separate unless Combine brims merges colliding brims inside this group.
        std::vector<Brim>         brims;
    };

    const ExtrusionEntityCollection& skirt() const { return m_skirt; }
    const std::vector<SkirtBrimGroup>& skirt_brim_groups() const { return m_skirt_brim_groups; }
    bool has_shared_per_object_skirt() const { return m_has_shared_per_object_skirt; }
    // The skirt goes round each object: the setting says so, or no nozzle reaches round the whole plate.
    bool skirt_per_object() const { return m_config.skirt_type == stPerObject || m_skirt_split_for_reach; }
    // Convex hull of the 1st layer extrusions, for bed leveling and placing the initial purge line.
    // It encompasses the object extrusions, support extrusions, skirt, brim, wipe tower.
    // It does NOT encompass user extrusions generated by custom G-code,
    // therefore it does NOT encompass the initial purge line.
    // It does NOT encompass MMU/MMU2 starting (wipe) areas.
    const Polygon&                   first_layer_convex_hull() const { return m_first_layer_convex_hull; }

    const PrintStatistics&      print_statistics() const { return m_print_statistics; }
    PrintStatistics&            print_statistics() { return m_print_statistics; }

    // Wipe tower support.
    bool                        has_wipe_tower() const;
    // Orca: has_wipe_tower() only says the prime tower is enabled for a plate that may change filaments.
    // This says the plate prints a tower whatever slicing finds; when false, whether it does depends on
    // the support that slicing generates.
    bool                        wipe_tower_certain_before_slicing() const;
    // Orca: the layering a prime tower needs, all objects sharing their layers. Empty if they do.
    StringObjectException       validate_wipe_tower_layering() const;
    // Mixed layer heights with a prime tower (tests/design_mixed_layer_heights_tower.md): true when the plate prints a
    // plate tower, its objects' layering differs in what validate_wipe_tower_layering() lets go (layer_height, PR 1, or
    // the variable layer height profiles / height range modifiers, PR 3) and none of the v1 exclusions applies (they are
    // part of the layering check: mixed nozzle sizes, rack nozzles included, first layer, raft, no sparse layers,
    // combined sparse layers, smooth timelapse, Local-Z, by object). Only config and model state: validate() and
    // ToolOrdering read the same answer before and after slicing. False on every plate the layering check passed before,
    // so those keep their G-code.
    bool                        wipe_tower_mixed_layering() const;
    // The finest object layer_height on the plate; the tower layers follow it when wipe_tower_mixed_layering() (on a
    // variable layer height plate the local threshold below takes over).
    double                      wipe_tower_mixed_layering_height() const;
    // PR 3: a mixed layering plate where an object has a variable layer height profile or height range modifiers. Its
    // tower threshold is local: the thinnest layer of the objects printing at each Z (ToolOrdering). Plates of fixed
    // layer heights keep the plate-wide threshold of PR 1.
    bool                        wipe_tower_mixed_layering_local() const;
    // Shared tool pass S3 (owner D5, 2026-12-12): a plate without a prime tower, printed by layer, whose objects differ in
    // layering (the test wipe_tower_mixed_layering() makes) and that none of the limits a tower plate has for the groups
    // rules out (different first layer heights, a raft, nozzles of different sizes, smooth timelapse, Local-Z or mixed
    // filaments). Its layers group, under mixed_layering_shared_pass, when that saves tool changes (a tool changer, the
    // U1 with its tower off, filament changes between objects). Only config and model state.
    bool                        shared_pass_layering_without_tower() const;
    // Orca #15146: the error validate() reports, last, for a prime tower whose estimated body leaves the
    // bed shape (a delta or custom bed's missing corner); empty when it fits or there is no tower.
    std::string                 prime_tower_off_bed_error() const;
    const WipeTowerData&        wipe_tower_data(size_t filaments_cnt = 0) const;
    // The plate tower as estimated before slicing (what wipe_tower_data() reports until the tower step is done), from the
    // inputs the GUI's and the CLI's placement estimate (PartPlate::estimate_wipe_tower_footprint()) takes. Mixed layer
    // heights (PR 2) size it for the tool changes its tower layers hold (mixed_layering_purge_factor()). With
    // `shared_pass` (S3) the tower layers of the shared tool pass groups when the slice is sure to make them
    // (mixed_layering_shared_estimate()); false gives PR 3's box, which is never smaller. The size also depends on how
    // many nozzles the filaments are on; `filament_map`: the map to read that from instead of the config's, in which a
    // slice leaves the one it computed.
    // `config`: settings to read instead of the print's own.
    WipeTowerFootprint          estimate_plate_wipe_tower_footprint(bool shared_pass = true, const std::vector<int> *filament_map = nullptr,
                                                                    const PrintConfig *config = nullptr) const;
    // Per nozzle, whether it reaches the whole prime tower, estimated like that. Empty when there is nothing to choose: one
    // nozzle, no tower, every nozzle reaches the same bed, or no nozzle reaches it.
    std::vector<bool>           prime_tower_reach(const std::vector<int> *filament_map, const PrintConfig *config = nullptr) const;
    // Each object's layer_height and height; for an object with a variable layer height profile or height range modifiers
    // also the layers it will print (planned_object_layering()); and on a plate whose layering differs its filaments.
    std::vector<MixedLayeringObject> mixed_layering_objects() const;
    // Mixed layer heights: the tool changes of the sliced plate made on layers that purge on the tower layer below (the
    // slicing note's count; 0 before the tower step and on plates whose objects share one layer height).
    size_t                      mixed_layering_extra_tool_changes() const;
    // Ladder L2 (D10): the slicing note's last sentence, naming the layer heights that would share every tool change
    // (mixed_layering_whole_multiples(): the nearest whole multiple of the finest object height within the nozzles' own
    // min / max layer height). Empty when every object already prints a whole multiple, when one of them has none within
    // the limits, or when an object has a variable layer height profile or height range modifiers.
    std::string                 mixed_layering_height_hint() const;

    // Per-object prime towers (see ObjectTowerPlan).
    // The plate asks for them: printed by object, more than one printed copy, prime_tower_per_object on and the prime
    // tower kept on by normalize_fdm_2 (more than one filament, no spiral vase), no smooth timelapse.
    // has_wipe_tower() (the plate tower) is false on such a plate, as it was when normalize turned the tower off.
    bool                        object_towers_requested() const;
    // Why a plate that asks for them gets none (a feature that does not combine with them); empty when none.
    std::string                 object_towers_unsupported_reason() const;
    bool                        object_tower_mode() const { return this->object_towers_requested() && this->object_towers_unsupported_reason().empty(); }
    // Where the towers go (empty unless object_tower_mode()). Model geometry and config only: the same before slicing.
    ObjectTowerPlan             plan_object_towers() const;
    // At least one tower was generated (process(), psWipeTower).
    bool                        has_object_wipe_towers() const { return !m_object_wipe_towers.empty(); }
    const std::vector<std::unique_ptr<ObjectWipeTower>> &object_wipe_towers() const { return m_object_wipe_towers; }
    // The tower generated for that copy, or null.
    const ObjectWipeTower      *object_wipe_tower(const PrintInstance *instance) const;
    // The towers' used filament and tool changes summed (the plate statistics of a print with object towers).
    const WipeTowerData        &object_tower_statistics() const { return m_object_tower_statistics; }
    // Printed copies on the plate (what normalize_fdm_2 counts as objects).
    size_t                      printed_copies_count() const;
    // The pauses, filament changes and custom G-code set at a height in the preview are printed: by layer, and by object
    // when one copy is printed. With several copies printed one after the other every height comes once per copy, so they
    // are left out; by_object_custom_gcodes_notice() says so (empty when nothing is left out).
    bool                        custom_gcodes_at_height_apply() const;
    std::string                 by_object_custom_gcodes_notice() const;
    // Re-run clearance with current instance / tower / z_offset / toolhead values and
    // copy the matching TCR into wipe_tower_data().final_purge. Safe when the tower
    // step was skipped (N2: drag object or tower, change clearance, change z_offset).
    void                        select_final_purge_variant() { this->select_final_purge_variant(m_wipe_tower_data); }
    // The same for the plate tower generated into data (_make_wipe_tower(data, nullptr, pos)).
    void                        select_final_purge_variant(WipeTowerData &data);
    const ToolOrdering& 		tool_ordering() const { return m_tool_ordering; }
    // Orca/BambuStudio: the 0-based physical filaments the first layer prints with (first_layer = true), or the
    // whole print (false). Set when the skirt and brim are made.
    void set_slice_used_filaments(const std::vector<unsigned int> &first_layer_used_filaments, const std::vector<unsigned int> &used_filaments)
    {
        m_slice_used_filaments_first_layer = first_layer_used_filaments;
        m_slice_used_filaments             = used_filaments;
    }
    std::vector<unsigned int>   get_slice_used_filaments(bool first_layer) const { return first_layer ? m_slice_used_filaments_first_layer : m_slice_used_filaments; }

    bool                        enable_timelapse_print() const;
    // Edge (consistent layer time PR 4): the single-filament time tower is on: the mode asks for it
    // (consistent_layer_time_tower_requested()), the prime tower is enabled, one filament (either tower type, PR 5).
    bool                        consistent_layer_time_tower() const;
    // The filaments the print uses (Print::extruders(true) without the tower filament), for the rule above.
    size_t                      consistent_layer_time_filament_count() const;
    // (print_z, mm3/s) of the part's outer walls: the time tower's conditioning loop rate (WipeTower and WipeTower2
    // set_time_tower()).
    std::vector<std::pair<float, float>> consistent_layer_time_conditioning() const;

	std::string                 output_filename(const std::string &filename_base = std::string()) const override;

	std::string                 get_model_name() const;
	std::string                 get_plate_number_formatted() const;

    size_t                      num_print_regions() const throw() { return m_print_regions.size(); }
    const PrintRegion&          get_print_region(size_t idx) const  { return *m_print_regions[idx]; }
    const ToolOrdering&         get_tool_ordering() const { return m_wipe_tower_data.tool_ordering; }
    const FakeWipeTower& get_fake_wipe_tower() const { return m_fake_wipe_tower; }
    // The towers this print lays, for the path conflict check: the plate's, or one per object that has its own.
    std::vector<ConflictTower> conflict_towers() const;

    //BBS: plate's origin related functions
    void set_plate_origin(Vec3d origin) { m_origin = origin; }
    const Vec3d get_plate_origin() const { return m_origin; }
    //BBS: export gcode from previous gcode file from 3mf
    void set_gcode_file_ready();
    void set_gcode_file_invalidated();
    // For the background thread that exported the G-code, when a step that then edits the file in place
    // (post-processing scripts or plugins) failed and may have left it half edited: the next run exports
    // the G-code again instead of reusing it. Also for GCode::do_export(), when the exported file is gone.
    void invalidate_gcode_export_from_worker() { this->invalidate_step_from_worker(psGCodeExport); }
    void export_gcode_from_previous_file(const std::string& file, GCodeProcessorResult* result, ThumbnailsGeneratorCallback thumbnail_cb = nullptr);
    // Re-reads the moves and line offsets of `result` from its G-code file after the file was rewritten in
    // place (post-processing scripts or plugins), so the preview and its G-code window follow the file on
    // disk. Everything else in `result` was computed while slicing and is kept. If the file cannot be
    // re-read, the moves are kept and the line offsets are cleared, which hides the G-code window.
    // Also brings back the moves of a result whose moves were released (Low RAM mode, moves_released).
    // False when the file could not be read.
    bool reload_gcode_moves(GCodeProcessorResult* result) const;

    // Low RAM mode (tests/design_low_memory_slicing.md, T1): once this plate's G-code is exported, free the
    // layers and support layers of every object and mark every step undone except psGCodeExport, the state
    // a plate whose G-code was loaded from a 3MF is in. The G-code file, the statistics, the tool ordering,
    // the wipe tower data and the conflict result are kept, so the plate stays sliced: viewing it re-reads its
    // moves from the file, sending or exporting it uses the file, and any change that invalidates the export
    // slices it again from posSlice. Call only while nothing is processing this print. True if it freed layers.
    bool release_slice_data();
    // True after release_slice_data() until the G-code is exported again (or invalidated).
    bool slice_data_released() const { return m_slice_data_released && this->is_step_done(psGCodeExport); }

    // Whether the exported G-code carries the costs: the "; filament cost" and "; total filament cost"
    // lines, and filament_cost and time_cost (the machine rate) in the CONFIG_BLOCK. Everything else in the
    // file is the same either way. A GUI preference ("gcode_include_filament_prices", default off,
    // applied by BackgroundSlicingProcess) and a CLI switch (--no-filament-prices); a Print built
    // any other way keeps today's G-code (on). Not a config key, so it never reaches presets,
    // projects or the G-code itself. Returns true when the change invalidated an exported G-code.
    bool set_gcode_filament_prices(bool include);
    bool gcode_filament_prices() const { return m_gcode_filament_prices; }
    // Edge (tests/design_tower_only_flush.md, PR 2 / PR 3): the plate tower took the flush on a printer whose firmware is
    // handed the flush (flush_into_prime_tower_experimental(): H2S, A1, A1 mini). Its sliced files then carry
    // tower_flush_zeroed_keys() as zeros (zero_tower_flush_keys()); slicing itself used the real values.
    bool exports_zeroed_flush_volumes() const;
    // D8: the plate tower holding the flush covers more than tower_flush_large_share() of the bed: a NON_CRITICAL warning
    // (SlicingTowerFlushLarge) on psWipeTower. Called right after the plate tower is made.
    void warn_if_tower_flush_large();
    // Mixed layer heights with a prime tower (D3, PR 2): a NON_CRITICAL note with the extra tool changes the plate makes
    // (SlicingMixedLayeringToolChanges) and, when the tower covers more than tower_flush_large_share() of the bed and the
    // flush warning above did not say so, a NON_CRITICAL warning (SlicingMixedLayeringTowerLarge). On psWipeTower, right
    // after warn_if_tower_flush_large(); nothing on a plate whose objects share one layer height.
    void warn_mixed_layering();
    // PR 3: the tower made against the objects and the pre-slice box `estimate` (SlicingMixedLayeringTowerPlacement), on
    // psSkirtBrim (moving the tower or an object re-runs that step, not psWipeTower).
    void warn_mixed_layering_tower_placement(const WipeTowerFootprint &estimate);

    // "Run post-processing after slicing" (EdgeSlicer, owner 2026-12-01). The GUI preference
    // "post_process_after_slicing" (default on), applied by BackgroundSlicingProcess, or the CLI switch; a Print built
    // any other way keeps the old split (only Bambu printers post-process after slicing). Not a config key. A change
    // invalidates the exported G-code only when it changes where this print post-processes (not a Bambu printer)
    // and there is something to run, so the next slice re-exports and post-processes as asked. Returns true then.
    bool set_post_process_after_slicing(bool on);
    // Whether this print post-processes its G-code in place right after exporting it (post_process_after_slicing()).
    bool post_processes_after_slicing() const;
    // Called by whoever ran the scripts and plugins in place on the exported G-code (BackgroundSlicingProcess, the CLI):
    // ties the run to this G-code export, with the SLIC3R_PP_OUTPUT_NAME the scripts saw and the output name they
    // asked for (the same when nothing asked for a rename).
    void record_gcode_post_processed(const std::string &seen_output_name, const std::string &requested_output_name);
    // True when the current exported G-code (psGCodeExport done, same export) was post-processed in place: exports,
    // uploads and packed .gcode.3mf files use it as it is and never run the scripts again. Any re-export or
    // invalidation of the G-code (a post_process or plugin change, a re-slice) makes it false. G-code loaded from a
    // 3MF is never marked. The names are filled when given and the result is true.
    bool gcode_post_processed(std::string *seen_output_name = nullptr, std::string *requested_output_name = nullptr) const;
    // The run itself, shared by the GUI (BackgroundSlicingProcess::process_fff()) and the CLI: runs the scripts and
    // plugins of `config` (full_print_config() when null) in place on the exported G-code at gcode_path with host "File"
    // and SLIC3R_PP_OUTPUT_NAME = seen_output_name, re-reads result's moves from the edited file when result is given
    // (the preview), and records the run with this export. False when there was nothing to run. When a script or plugin
    // fails (ExportError) or the run is canceled, the export is invalidated (the file may be half edited) and the
    // exception goes on.
    bool post_process_gcode_after_slicing(const std::string &gcode_path, const std::string &seen_output_name,
                                          GCodeProcessorResult *result, const DynamicPrintConfig *config = nullptr);
    //BBS: add modify_count logic
    int get_modified_count() const {return m_modified_count;}
    //BBS: add status for whether support used
    bool is_support_used() const {return m_support_used;}
    std::string get_conflict_string() const
    {
        std::string result;
        if (m_conflict_result) {
            result = "Found gcode path conflicts between object " + m_conflict_result.value()._objName1 + " and " + m_conflict_result.value()._objName2;
        }

        return result;
    }

    //BBS
    // rod_warning, when given, receives the non-blocking "tall and close to a later object" warning: on an i3 printer an
    // instance that reaches above extruder_clearance_height_to_rod, with a later instance closer to it in Y than
    // extruder_clearance_dist_to_rod (Bambu Studio's reach) but outside the reach the error above uses.
    static StringObjectException sequential_print_clearance_valid(const Print &print, Polygons *polygons = nullptr, std::vector<std::pair<Polygon, float>>* height_polygons = nullptr,
                                                                  StringObjectException *rod_warning = nullptr);
    // Orca: pre-slice clearance check for a prime tower compacted by "No sparse layers".
    static StringObjectException compacted_wipe_tower_clearance_valid(const Print &print, Polygons *polygons = nullptr, std::vector<std::pair<Polygon, float>>* height_polygons = nullptr);
    ConflictResultOpt            get_conflict_result() const { return m_conflict_result; }

    // Return 4 wipe tower corners in the world coordinates (shifted and rotated), including the wipe tower brim.
    Points first_layer_wipe_tower_corners(bool check_wipe_tower_existance=true) const;
    // Per-object prime towers: each generated tower's first-layer outline (brim included), on the bed (plate origin added).
    std::vector<Points> object_towers_first_layer_corners() const;

    //SoftFever
    bool &is_BBL_printer() { return m_isBBLPrinter; }
    const bool is_BBL_printer() const { return m_isBBLPrinter; }
    // Ooze prevention never acts with single extruder multi-material or on a Bambu Lab printer (which has its own
    // idle-nozzle pre-cooling). The G-code generator ignores the setting there; validate() refuses it on a Bambu Lab
    // printer, and with single extruder multi-material when the prime tower is on.
    bool ooze_prevention_unsupported() const { return m_config.single_extruder_multi_material.value || m_isBBLPrinter; }
    // Orca #12781: the wipe tower generator this print uses. Bambu Lab printers always get Type1;
    // the rest follow wipe_tower_type (default Type2). Same rule as resolve_wipe_tower_type(), plus
    // the GUI's vendor flag.
    WipeTowerType wipe_tower_type() const;
    CalibMode& calib_mode() { return m_calib_params.mode; }
    const CalibMode calib_mode() const { return m_calib_params.mode; }
    void set_calib_params(const Calib_Params& params);
    const Calib_Params& calib_params() const { return m_calib_params; }
    Vec2d translate_to_print_space(const Vec2d &point) const;
    // scaled point
    Vec2d translate_to_print_space(const Point &point) const;
    // Orca: precise counterpart of compacted_wipe_tower_clearance_valid(), run once the tower exists.
    void                validate_compacted_wipe_tower_clearance() const;
    static FilamentTempType get_filament_temp_type(const std::string& filament_type);
    static int get_hrc_by_nozzle_type(const NozzleType& type);
    static bool check_multi_filaments_compatibility(const std::vector<std::string>& filament_types);
    // similar to check_multi_filaments_compatibility, but the input is int, and may be negative (means unset)
    static bool is_filaments_compatible(const std::vector<int>& types);
    // get the compatible filament type of a multi-material object
    // Rule:
    // 1. LowTemp+HighLowCompatible=LowTemp
    // 2. HighTemp++HighLowCompatible=HighTemp
    // 3. LowTemp+HighTemp+...=HighLowCompatible
    // Unset types are just ignored.
    static int get_compatible_filament_type(const std::set<int>& types);

    bool is_all_objects_are_short() const {
        return std::all_of(this->objects().begin(), this->objects().end(), [&](PrintObject* obj) { return obj->print_z_max() < scale_(this->config().nozzle_height.value); });
    }
    
    // Orca: Implement prusa's filament shrink compensation approach
    // Both are decided by apply() from the filaments the model uses, before the PrintObject transformations are built.
    // Returns if all used filaments have same shrinkage compensations.
    bool has_same_shrinkage_compensations() const { return m_same_shrinkage_compensations; }
    // Returns scaling for each axis representing shrinkage compensations in each axis.
    Vec3d shrinkage_compensation() const { return m_shrinkage_compensation; }

    std::tuple<float, float> object_skirt_offset(double margin_height = 0) const;

protected:
    // Invalidates the step, and its depending steps in Print.
    bool                invalidate_step(PrintStep step);

private:
    //BBS
    static StringObjectException check_multi_filament_valid(const Print &print);

    bool                invalidate_state_by_config_options(const ConfigOptionResolver &new_config, const std::vector<t_config_option_key> &opt_keys);

    void                _make_skirt();
    void                make_skirt_brim_groups();
    // Every layer the combined skirt goes on has a filament whose nozzle reaches all of it.
    bool                combined_skirt_within_reach() const;
    // Print by object, run by process() on every call before psWipeTower: the filament -> nozzle grouping
    // (it used to run in GCode::_do_export), then the per-copy plan (m_by_object_plan).
    void                group_print_by_object();
    void                plan_print_by_object();
    // Generate a prime tower into data, its left front corner at pos (mm, plate coordinates as wipe_tower_x / y).
    // - inst == nullptr: the plate tower. process() calls it with m_wipe_tower_data and the plate's wipe_tower_x / y;
    //   it plans from the plate's tool ordering, inserts the tower-only layers into the first object's support layers,
    //   and sets up the fake tower and the final purge choice, as before.
    // - inst != nullptr: a tower for that printed copy alone (per-object prime towers). It plans from the copy's ordering
    //   in the by-object plan, keeps its tower-only layers in data.virtual_support_layers, and leaves the plate's fake
    //   tower and final purge alone. Nothing calls it this way yet.
    void                _make_wipe_tower(WipeTowerData &data, FakeWipeTower &walls, const PrintInstance *inst, const Vec2d &pos);
    // Per-object prime towers: generate one tower per towered copy of the plan into m_object_wipe_towers (psWipeTower), and
    // raise the copies printed without a tower as a warning of the active step.
    void                make_object_wipe_towers();
    // What the object towers were generated from (placements, print order, chained first filaments); a change re-runs
    // psWipeTower, which moving a copy alone does not invalidate.
    std::string         object_towers_signature() const;
    // The plate tower's position, the left front corner (wipe_tower_x / wipe_tower_y of this plate).
    Vec2d               plate_wipe_tower_position() const;
    void                finalize_first_layer_convex_hull();
    // Brim fins (Support/BrimFins.hpp, design 2.7): the support step does not see other objects, the tower or the bed
    // edge, so the brim step warns once when a fin's foot crosses one of them. It moves nothing.
    void                check_brim_fin_neighbours();

    static void append_model_object_extruders(const ModelObject &mo, std::vector<unsigned int> &extruders);
    // Orca #18065. Edge: a member, not static, as it checks the painted ids against the filament count.
    bool        append_painted_everywhere_extruders(const PrintObjectConfig &config, const ModelObject &mo, std::vector<unsigned int> &extruders) const;
    static bool append_support_extruders(const PrintObjectConfig &config, unsigned int num_extruders, std::vector<unsigned int> &extruders);
    void        append_tool_change_extruders(std::vector<unsigned int> &extruders) const;
    void        append_wipe_tower_extruder(std::vector<unsigned int> &extruders) const;
    void        append_brim_filament_extruders(std::vector<unsigned int> &extruders) const;
    void        update_shrinkage_compensation(size_t num_extruders);

    // Islands of objects and their supports extruded at the 1st layer.
    Polygons            first_layer_islands() const;

    PrintConfig                             m_config;
    PrintObjectConfig                       m_default_object_config;
    PrintRegionConfig                       m_default_region_config;
    MixedFilamentManager                    m_mixed_filament_mgr;
    PrintObjectPtrs                         m_objects;
    PrintRegionPtrs                         m_print_regions;
    bool                                    m_same_shrinkage_compensations { false };
    Vec3d                                   m_shrinkage_compensation { Vec3d::Ones() };
    // Ultra (dual-nozzle): filament->nozzle grouping result set externally before process(); null on
    // classic machines. Reset in clear().
    std::shared_ptr<MultiNozzleUtils::NozzleGroupResultBase> m_nozzle_group_result;
    // Print by object: see ByObjectPlan. Rebuilt by every process() call, cleared in clear().
    ByObjectPlan                                            m_by_object_plan;
    mutable size_t                                          m_by_object_plan_misses { 0 };
    // Per-object prime towers: the generated towers, what they were generated from, and their summed statistics.
    std::vector<std::unique_ptr<ObjectWipeTower>>           m_object_wipe_towers;
    std::string                                             m_object_towers_signature;
    ToolOrdering                                            m_object_tower_statistics_ordering;
    WipeTowerData                                           m_object_tower_statistics { m_object_tower_statistics_ordering };
    // EdgeSlicer: support_interface_nozzle_temperature resolved per filament (apply()).
    SupportInterfaceTemperatures                            m_support_interface_temperatures;
    // Object filament overrides PR 5: the nozzle temperature deltas by the settings alone (apply()).
    ObjectTemperatureDeltas                                 m_object_temperature_deltas;
    // The same with the filaments the free support really prints with, which only the tool ordering tells (process()), and
    // those filaments, in the order of m_objects.
    void                                                    resolve_printed_temperature_deltas();
    std::vector<std::set<unsigned int>>                     collect_borrowed_support_filaments() const;
    ObjectTemperatureDeltas                                 m_printed_temperature_deltas;
    std::vector<std::set<unsigned int>>                     m_borrowed_support_filaments;
    // Ultra (dual-nozzle): grouping inputs (see getters). Empty until an input-population pass fills them.
    std::vector<std::vector<DynamicPrintConfig>>            m_extruder_filament_info;
    // Payload handed to set_extruder_filament_info(), installed by apply() or install_pending_extruder_filament_info().
    std::vector<std::vector<DynamicPrintConfig>>            m_pending_extruder_filament_info;
    bool                                                    m_extruder_filament_info_pending { false };
    // apply() with the filament map the config carries. `decided`: the map apply() decided (filament_map_decided()), or empty.
    ApplyStatus                                             apply_with_map(const Model &model, DynamicPrintConfig new_full_config,
                                                                           const std::vector<int> &decided);
    // Installs the pending payload; the state mutex must be held. True when a grouping step was taken back.
    bool                                                    install_pending_extruder_filament_info_unguarded();
    std::unordered_map<int, std::unordered_map<int, double>> m_filament_print_time;
    std::vector<std::set<int>>                             m_geometric_unprintable_filaments;
    // tool_ordering_reach() the tower step's tool ordering was planned with, and, on an automatic map, the filaments the
    // objects' walls and infill and the prime tower's place keep off each nozzle.
    std::vector<unsigned int>                              m_tool_ordering_reach;
    std::vector<std::set<int>>                             m_planned_unprintable_filaments;
    // prime_into_model_signature() the parts that prime the tools were chosen with ("": none were).
    std::string                                            m_prime_into_model_signature;
    // Ultra (Phase 10): AMS-aware grouping inputs kept out of the print config (see accessors).
    std::vector<std::string>                              m_ultra_ams_count;
    bool                                                  m_ultra_force_match_mode = false;
    // filament_map as the config last handed it to apply(): the grouping's INPUT. A slice on a
    // dual-nozzle Bambu printer overwrites m_config.filament_map with the map it computed (ToolOrdering),
    // so apply() compares an incoming map with this, not with that output (see keep_sliced_filament_map).
    std::vector<int>                                      m_filament_map_input;
    // See filament_map_decided(). The map (1-based, empty without one) is for apply() only; the slicing thread reads the flag,
    // which changes with the grouping steps taken back.
    bool                                                  m_filament_map_decided { false };
    std::vector<int>                                      m_decided_filament_map;
    std::shared_ptr<FilamentMapDecisionCache>             m_filament_map_decision;
    MixedPlateBedFirstLayer                               m_mixed_bed_first_layer;
    PrintModeState                                        m_print_mode;
    std::vector<double>                                   m_plate_bed_slab_nozzles;
    // filament_volume_type as the config last handed it to apply(). On a dual-nozzle printer with High Flow
    // support, or one with a nozzle rack, the slice rewrites m_config.filament_volume_type for the nozzles the grouping took
    // (follow_nozzle_flow_types); same keep rule as m_filament_map_input.
    std::vector<int>                                      m_filament_volume_type_input;
    // Flow variants PR 1: the unresolved per-variant printer values (every slot, before
    // resolve_printer_extruder_variants) of the last apply() on a mixed-drive grouping machine (X2D), else null.
    // Read by realign_printer_variants_to_filament_map from the slicing thread, hence the mutex.
    std::shared_ptr<const DynamicPrintConfig>             m_printer_variant_layout;
    std::mutex                                            m_printer_variant_layout_mutex;
    // Print config keys that differed in the last apply() (diagnostics for the GUI).
    std::vector<std::string>                              m_last_apply_changed_keys;

    //SoftFever
    // Set by the GUI (BackgroundSlicingProcess) and the CLI before export. It must still have a defined
    // value for a Print built any other way (tests, tools): as an uninitialized member of a stack Print it
    // was garbage, and a non-zero byte moved the whole config dump into the G-code header.
    bool m_isBBLPrinter = false;
    // See set_gcode_filament_prices().
    bool m_gcode_filament_prices = true;
    // See set_post_process_after_slicing() and record_gcode_post_processed().
    bool m_post_process_after_slicing = false;
    struct GCodePostProcessRecord
    {
        size_t      export_timestamp { 0 }; // psGCodeExport's timestamp of the export that was post-processed
        std::string seen_output_name;
        std::string requested_output_name;
    };
    GCodePostProcessRecord m_gcode_post_process_record;
    mutable std::mutex     m_gcode_post_process_mutex;

    // Ordered collections of extrusion paths to build skirt loops and brim.
    ExtrusionEntityCollection               m_skirt;
    std::vector<SkirtBrimGroup>             m_skirt_brim_groups;
    bool                                    m_has_shared_per_object_skirt { false };
    // The combined skirt was laid per object, because no nozzle reaches round the whole plate.
    bool                                    m_skirt_split_for_reach { false };
    std::optional<std::vector<ReachDemand>> m_brim_reach_demands;
    // Orca: Object-keyed brim paths kept for existing code.
    std::map<ObjectID, ExtrusionEntityCollection>         m_brimMap;
    // Orca: Actual brim paths keyed by object instance.
    std::map<ObjectInstanceID, ExtrusionEntityCollection> m_brimMapByInstance;
    // Edge: objects whose brim was merged onto instance 0 (nearest-wall fallback), shared by all their instances.
    std::set<ObjectID>                                    m_brimMergedObjects;
    // Orca: Translated brim areas keyed by instance, used to find touching brims.
    std::map<ObjectInstanceID, ExPolygons>                m_objectBrimAreasByInstance;
    // Chameleon brim: foreign-extruder brim runs partitioned out of m_brimMap,
    // keyed by object then by the extruder that should print them.
    std::map<ObjectID, std::map<unsigned int, ExtrusionEntityCollection>> m_brimMapByExtruder;
    // Convex hull of the 1st layer extrusions.
    // It encompasses the object extrusions, support extrusions, skirt, brim, wipe tower.
    // It does NOT encompass user extrusions generated by custom G-code,
    // therefore it does NOT encompass the initial purge line.
    // It does NOT encompass MMU/MMU2 starting (wipe) areas.
    Polygon                                 m_first_layer_convex_hull;
    Points                                  m_skirt_convex_hull;

    // Following section will be consumed by the GCodeGenerator.
    ToolOrdering 							m_tool_ordering;
    WipeTowerData                           m_wipe_tower_data {m_tool_ordering};
    std::vector<unsigned int>               m_slice_used_filaments;
    std::vector<unsigned int>               m_slice_used_filaments_first_layer;

    // Estimated print time, filament consumed.
    PrintStatistics                         m_print_statistics;
    bool                                    m_support_used {false};
    // Low RAM mode: release_slice_data() freed the layers (see slice_data_released()).
    bool                                    m_slice_data_released {false};

    //BBS: plate's origin
    // Eigen does not value-initialise a Vec3d member, and a Print built without
    // set_plate_origin() (the test harness, the CLI) then reads garbage here.
    // wipe_tower_x + m_origin(0) became +-inf, scale_() of which is INT64_MIN, and
    // the translated prime-tower hull tripped ClipperLib's range test in validate().
    Vec3d   m_origin { Vec3d::Zero() };
    //BBS: modified_count
    int     m_modified_count {0};
    //BBS
    ConflictResultOpt m_conflict_result;
    FakeWipeTower     m_fake_wipe_tower;
    
    //SoftFever: calibration
    Calib_Params m_calib_params;

    // This run's copy of the registered dispatcher (set at the start of process()).
    SlicingPipelineHookFn m_pipeline_hook;
    bool m_pipeline_plugin_active { false };
    void run_pipeline_hook(SlicingPipelineStepPlugin step, const PrintObject* object) {
        if (m_pipeline_plugin_active && m_pipeline_hook)
            m_pipeline_hook(*this, object, step);
    }

    // To allow GCode to set the Print's GCodeExport step status.
    friend class GCode;
    // Allow PrintObject to access m_mutex and m_cancel_callback.
    friend class PrintObject;
    // Tests of _make_wipe_tower(data, inst, pos) (tests/fff_print/test_wipe_tower_data.cpp).
    friend struct WipeTowerDataTestAccess;

public:
    //BBS: this was a print config and now seems to be useless so we move it to here
    // ORCA: parameter below is now back to being a user option (min_skirt_length)
    //static float min_skirt_length;
};


// ---------------------------------------------------------------------------------------------
// Clearance rule for a prime tower compacted by wipe_tower_no_sparse_layers. Shared by the precise
// check that runs on the real extrusions, the pre-slice estimate that feeds the plater with collision
// polygons, and the plater's own live preview while the user drags the tower or an object around.
// Keeping the rule in one place is what stops those three from drifting apart and reporting different
// things for the same plate.
// ---------------------------------------------------------------------------------------------

// Half of a clearance distance, the share each of the two outlines carries. Sequential printing splits
// extruder_clearance_radius between the two object hulls this way; the tower checks split their
// clearances between the tower ring and the instance hull for the same reason, so that the two
// outlines the plater draws touch precisely when the check trips. The 0.2 mm comes off first: it is
// the rounding slack the sequential check applies, 0.1 mm per side.
inline double compacted_tower_half_clearance(double clearance) { return 0.5 * (clearance - 0.2); }

// Keep-out geometry a compacted tower projects onto the plate, derived from its bare footprint.
struct CompactedTowerZone
{
    // Footprint the checks work on: the raw outline grown by the spiral Z-hop envelope.
    Polygon     hull;
    // hull grown by half the toolhead radius; an object whose own half-grown hull reaches into it is
    // hit by the head body. This is also the ring the plater draws.
    Polygons    grown_body;
    // hull grown by half the bare nozzle cone radius, the innermost tier.
    Polygons    grown_nozzle;
    // hull bounding box, the Y band the rod sweeps.
    BoundingBox bbox_rod;
    // Full body clearance, of which grown_body carries half. Which of the two tiers applies is decided
    // per object rather than here; see compacted_wipe_tower_clearance().
    double      body_radius { 0. };

    bool empty() const { return hull.points.empty(); }
};

// Per-side padding a bare wipe tower outline needs before the clearance checks may treat it as the
// tower's footprint. Callers whose outline already carries the first-layer brim pass zero for it.
// Shared by the pre-slice estimate and the plater's live preview: both start from an outline that
// falls short of the printed tower in the same two ways, and padding them by different amounts is
// exactly how the preview and the validation behind it would end up disagreeing.
double compacted_tower_footprint_padding(const PrintConfig &config, double brim_width);

// Mixed layer heights with a prime tower (PR 3): a model object's layering before slicing, for the GUI's and the CLI's
// pre-slice estimate (PartPlate); Print reads its own objects'. The same calls as the slice: PrintObject's slicing
// parameters over the object's top (ModelObject::max_z()) and the Z shrinkage compensation, then
// PrintObject::update_layer_height_profile() and generate_object_layers().
// - layer_zs: the print_z of each layer, when the object has a variable layer height profile or height range modifiers;
//   empty otherwise (its layers are then the first layer and layer_height up to its top).
// - profile: its layer height profile, only when with_profile (for mixed_layering_heights_differ(), which needs every
//   object's profile once one object has custom layering).
// filaments: the plate's 0-based filaments. The Z shrinkage compensation is theirs when they all agree, else none, as
// Print::update_shrinkage_compensation() decides it (Print also counts the tower's own filament: a plate whose filaments
// disagree only through that one is planned without compensation, a fraction of a percent off in Z).
// It is the plan of the first instance; copies of another size get slicing parameters of their own in Print.
struct PlannedObjectLayering
{
    std::vector<double> layer_zs;
    std::vector<double> profile;
};
PlannedObjectLayering planned_object_layering(const DynamicPrintConfig &full_config, const ModelObject &object,
                                              const std::vector<unsigned int> &filaments, bool with_profile);
// The Z (and XY) shrinkage compensation Print::update_shrinkage_compensation() gives a plate printing with `filaments`
// (0-based; empty: all of the config's): the filaments' own when they all agree, else none.
Vec3d planned_shrinkage_compensation(const DynamicPrintConfig &full_config, const std::vector<unsigned int> &filaments);

// Grow a bare tower footprint (bed frame, scaled) into its keep-out zone.
CompactedTowerZone compacted_wipe_tower_zone(const PrintConfig &config, const Polygon &tower_footprint);

// How far an object may rise above the compacted tower base before the toolhead hits it.
struct CompactedTowerClearance
{
    // Height the object may reach above the tower base. Zero means it may not rise at all.
    double allowed_rise;
    // Clearance that applies once the object stands clear of the toolhead in XY, i.e. rod or lid.
    double far_clearance;
    // The object sits within the toolhead radius, so the head body limits it rather than the rod.
    bool   near_body;
    // The object sits within the nozzle cone, so it may not rise above the tower at all.
    bool   near_nozzle;
    // Horizontal clearance this particular object has to keep from the tower: the full toolhead
    // radius once it rises past the nozzle cone, the bare cone while it stays below. It is what the
    // error message quotes and what the plater grows the object outline by.
    double body_clearance;
};

// object_rise is the height above the tower base that the caller is going to compare against
// allowed_rise. It also selects the horizontal tier, so the two cannot disagree.
CompactedTowerClearance compacted_wipe_tower_clearance(const PrintConfig &config, const CompactedTowerZone &zone,
                                                      const Polygon &inst_hull, double object_rise);

// The filament (1-based) each object's brim belongs to: the chosen brim filament, else its first layer's walls.
std::map<ObjectID, unsigned int> getObjectExtruderMap(const Print &print);

// True when dropping the nozzle from each object's top down to purge_z would still pass the
// compacted-tower clearance rules (toolhead body, nozzle cone, and the rod's shared-Y band).
bool final_purge_drop_clearance_ok(const Print &print, double purge_z);

// This object was judged on a tier reaching past the bare nozzle cone, so the wide ring is the one its
// outline has to be drawn against.
inline bool compacted_tower_body_tier(const CompactedTowerClearance &clearance)
{
    return clearance.body_clearance > double(MAX_OUTER_NOZZLE_DIAMETER);
}

// Keep-out rings to draw around the tower. The nozzle one always applies; the wide body one is drawn
// only when some object on the plate is actually measured against it, otherwise it would show a
// keep-out zone no object can violate.
Polygons compacted_wipe_tower_rings(const CompactedTowerZone &zone, bool any_body_tier);

// Outline to hand the plater for an offending object: the instance hull grown by the same half
// clearance the check grew it by, which is CompactedTowerClearance::body_clearance for that object.
// Sequential printing reports its hulls the same way, and it doubles as the fix for the bare hull
// being unusable on screen, where drawn flat it hides under the object and drawn at the height limit
// it ends up buried inside the mesh.
Polygon compacted_wipe_tower_offender_outline(const Polygon &inst_hull, double body_clearance);

} /* slic3r_Print_hpp_ */

#endif
