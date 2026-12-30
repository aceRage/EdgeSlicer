#ifndef ARRANGE_HPP
#define ARRANGE_HPP

#include "ExPolygon.hpp"
#include "PrintConfig.hpp"
#include "Print.hpp"
#include "ExtruderAreas.hpp"

#include <optional>

#define BED_SHRINK_SEQ_PRINT 5

namespace Slic3r {

class BoundingBox;

namespace arrangement {

/// A geometry abstraction for a circular print bed. Similarly to BoundingBox.
class CircleBed {
    Point center_;
    double radius_;
public:

    inline CircleBed(): center_(0, 0), radius_(std::nan("")) {}
    explicit inline CircleBed(const Point& c, double r): center_(c), radius_(r) {}

    inline double radius() const { return radius_; }
    inline const Point& center() const { return center_; }
};

/// Representing an unbounded bed.
struct InfiniteBed {
    Point center;
    explicit InfiniteBed(const Point &p = {0, 0}): center{p} {}
};

/// A logical bed representing an object not being arranged. Either the arrange
/// has not yet successfully run on this ArrangePolygon or it could not fit the
/// object due to overly large size or invalid geometry.
static const constexpr int UNARRANGED = -1;

/// Input/Output structure for the arrange() function. The poly field will not
/// be modified during arrangement. Instead, the translation and rotation fields
/// will mark the needed transformation for the polygon to be in the arranged
/// position. These can also be set to an initial offset and rotation.
///
/// The bed_idx field will indicate the logical bed into which the
/// polygon belongs: UNARRANGED means no place for the polygon
/// (also the initial state before arrange), 0..N means the index of the bed.
/// Zero is the physical bed, larger than zero means a virtual bed.
struct ArrangePolygon {
    ExPolygon poly;                 /// The 2D silhouette to be arranged
    Vec2crd   translation{0, 0};    /// The translation of the poly
    double    rotation{0.0};        /// The rotation of the poly in radians
    coord_t   inflation = 0;        /// Arrange with inflated polygon
    int       bed_idx{UNARRANGED};  /// To which logical bed does poly belong...
    int       priority{0};
    //BBS: add locked_plate to indicate whether it is in the locked plate
    int       locked_plate{ -1 };
    bool      is_virt_object{ false };
    bool      is_extrusion_cali_object{ false };
    bool      is_wipe_tower{ false };
    bool      has_tree_support{false};
    //BBS: add row/col for sudoku-style layout
    int       row{0};
    int       col{0};
    std::vector<int> extrude_ids{};      /// extruder_id for least extruder switch
    int filament_temp_type{ -1 };
    int       bed_temp{0};         ///bed temperature for different material judge
    int       print_temp{0};      ///print temperature for different material judge
    int       first_bed_temp{ 0 };      ///first layer bed temperature for different material judge
    int       first_print_temp{ 0 };      ///first layer print temperature for different material judge
    int       vitrify_temp{ 0 };   // max bed temperature for material compatibility, which is usually the filament vitrification temp
    int       itemid{ 0 };         // item id in the vector, used for accessing all possible params like extrude_id
    int       is_applied{ 0 };     // transform has been applied
    double    height{ 0 };         // item height
    double    brim_width{ 0 };     // brim width
    std::string name;

    // The turns the arrange may choose from, added to `rotation`, first choice first (see
    // update_selected_items_axis_align). Only a zero: ArrangeParams::allow_rotations decides.
    std::vector<double> allowed_rotations = {0.};
    // Take the first of allowed_rotations that finds a place. Otherwise a later one is taken only
    // when it packs clearly better than the first.
    bool prefer_first_rotation{ false };

    /// Optional setter function which can store arbitrary data in its closure
    std::function<void(const ArrangePolygon&)> setter = nullptr;

    /// Helper function to call the setter with the arrange data arguments
    void apply() {
        if (setter && !is_applied) {
            setter(*this);
            is_applied = 1;
        }
    }

    /// Test if arrange() was called previously and gave a successful result.
    bool is_arranged() const { return bed_idx != UNARRANGED; }

    inline ExPolygon transformed_poly() const
    {
        ExPolygon ret = poly;
        ret.rotate(rotation);
        ret.translate(translation.x(), translation.y());

        return ret;
    }
};

using ArrangePolygons = std::vector<ArrangePolygon>;

/// "Align to Y axis": turn a long object so its long side runs along Y.
enum class AlignToY {
    Off,
    IfBetter, /// Only when that packs better than the angle the object has. The default on bed-slingers, by layer.
    Prefer    /// Whenever the object finds a place that way, else it keeps its angle. The user asked for it.
};

/// What "Align to Y axis" does, from the user's choice (if there is one) and the printer. A plate printed
/// by object is not aligned by default: turning a part moves its seams and wins nothing there.
/// Auto-rotate picks its own angles, so it switches the alignment off.
AlignToY resolve_align_to_y(std::optional<bool> choice, bool bed_slinger, bool by_object, bool auto_rotate);

/// The application config key ("arrange" section) the user's choice is remembered under. Bed-slingers and
/// the other printers have one each, for every print mode (`mode_postfix`: "_fff", "_fff_seq_print", "_sla").
std::string align_to_y_config_key(bool bed_slinger, const std::string &mode_postfix);

/// Whether the bed moves along Y (printer_structure "i3").
bool is_bed_slinger(const DynamicPrintConfig &printer_config);

struct ArrangeParams {

    /// The minimum distance which is allowed for any
    /// pair of items on the print bed in any direction.
    coord_t min_obj_distance = 0;

    /// The accuracy of optimization.
    /// Goes from 0.0 to 1.0 and scales performance as well
    float accuracy = 1.f;

    /// Allow parallel execution.
    bool parallel = true;

    bool allow_rotations = false;

    bool do_final_align = true;

    //BBS: add specific arrange params
    bool  allow_multi_materials_on_same_plate = true;
    bool  avoid_extrusion_cali_region         = true;
    bool  is_seq_print                        = false;
    AlignToY align_to_y_axis                  = AlignToY::Off;
    float bed_shrink_x = 1;
    float bed_shrink_y = 1;
    float brim_skirt_distance = 0;
    float clearance_height_to_rod = 0;
    float clearance_height_to_lid = 0;
    float clearance_radius = 0;
    float object_skirt_offset = 0;
    float nozzle_height = 0;
    float printable_height = 256.0;
    // Orca: how far (scaled) the polygon of a prime tower compacted by "No sparse layers" was grown
    // past the tower itself, or negative when the tower is not compacted.
    coord_t compacted_tower_growth = -1;
    float   clearance_dist_to_rod  = 0;
    Vec2d align_center{ 0.5,0.5 };

    ArrangePolygons excluded_regions;   // regions cant't be used
    ArrangePolygons nonprefered_regions; // regions can be used but not prefered

    /// Progress indicator callback called when an object gets packed.
    /// The unsigned argument is the number of items remaining to pack.
    // Default: silent. Callers that report progress install their own (the old default printed
    // "st=<n>, " to stdout on every packed item, which leaked into CLI and unit-test output).
    std::function<void(unsigned, std::string)> progressind = [](unsigned, std::string) {};

    std::function<void(const ArrangePolygon &)> on_packed;

    /// A predicate returning true if abort is needed.
    std::function<bool(void)>     stopcondition;

    ArrangeParams() = default;
    explicit ArrangeParams(coord_t md) : min_obj_distance(md) {}
    // to json format
    std::string to_json() const{
        std::string ret = "{";
        ret += "\"min_obj_distance\":" + std::to_string(min_obj_distance) + ",";
        ret += "\"accuracy\":" + std::to_string(accuracy) + ",";
        ret += "\"parallel\":" + std::to_string(parallel) + ",";
        ret += "\"allow_rotations\":" + std::to_string(allow_rotations) + ",";
        ret += "\"do_final_align\":" + std::to_string(do_final_align) + ",";
        ret += "\"allow_multi_materials_on_same_plate\":" + std::to_string(allow_multi_materials_on_same_plate) + ",";
        ret += "\"avoid_extrusion_cali_region\":" + std::to_string(avoid_extrusion_cali_region) + ",";
        ret += "\"is_seq_print\":" + std::to_string(is_seq_print) + ",";
        ret += "\"align_to_y_axis\":" + std::to_string(int(align_to_y_axis)) + ",";
        ret += "\"bed_shrink_x\":" + std::to_string(bed_shrink_x) + ",";
        ret += "\"bed_shrink_y\":" + std::to_string(bed_shrink_y) + ",";
        ret += "\"brim_skirt_distance\":" + std::to_string(brim_skirt_distance) + ",";
        ret += "\"clearance_height_to_rod\":" + std::to_string(clearance_height_to_rod) + ",";
        ret += "\"clearance_height_to_lid\":" + std::to_string(clearance_height_to_lid) + ",";
        ret += "\"clearance_radius\":" + std::to_string(clearance_radius) + ",";
        ret += "\"printable_height\":" + std::to_string(printable_height) + ",";
        return ret;
    }

};

void update_arrange_params(ArrangeParams& params, const DynamicPrintConfig* print_cfg, const ArrangePolygons& selected);

void update_selected_items_inflation(ArrangePolygons& selected, const DynamicPrintConfig* print_cfg, ArrangeParams& params);

void update_unselected_items_inflation(ArrangePolygons& unselected, const DynamicPrintConfig* print_cfg, const ArrangeParams& params);

// Offers every object with a clear long axis the angle that lays it along Y, beside the angle it has
// (ArrangePolygon::allowed_rotations). arrange() chooses; nothing is turned here.
void update_selected_items_axis_align(ArrangePolygons& selected, const DynamicPrintConfig* print_cfg, const ArrangeParams& params);

Points get_shrink_bedpts(const DynamicPrintConfig* print_cfg, const ArrangeParams& params);

/**
 * \brief Arranges the input polygons.
 *
 * WARNING: Currently, only convex polygons are supported by the libnest2d
 * library which is used to do the arrangement. This might change in the future
 * this is why the interface contains a general polygon capable to have holes.
 *
 * \param items Input vector of ArrangePolygons. The transformation, rotation
 * and bin_idx fields will be changed after the call finished and can be used
 * to apply the result on the input polygon.
 */
template<class TBed> void arrange(ArrangePolygons &items, const ArrangePolygons &excludes, const TBed &bed, const ArrangeParams &params = {});

// A dispatch function that determines the bed shape from a set of points.
template<> void arrange(ArrangePolygons &items, const ArrangePolygons &excludes, const Points &bed, const ArrangeParams &params);

extern template void arrange(ArrangePolygons &items, const ArrangePolygons &excludes, const BoundingBox &bed, const ArrangeParams &params);
extern template void arrange(ArrangePolygons &items, const ArrangePolygons &excludes, const CircleBed &bed, const ArrangeParams &params);
extern template void arrange(ArrangePolygons &items, const ArrangePolygons &excludes, const Polygon &bed, const ArrangeParams &params);
extern template void arrange(ArrangePolygons &items, const ArrangePolygons &excludes, const InfiniteBed &bed, const ArrangeParams &params);

// EdgeSlicer "Avoid nozzle reach zones": the strips of the bed only one nozzle reaches
// (ExtruderAreas::only, from extruder_printable_area; H2D, H2C, X2D) as fixed virtual items on beds
// 0 .. num_beds - 1, in the same form as PartPlateList::preprocess_exclude_areas() gives the bed
// exclusion areas, so the arranged objects stay in the area every nozzle reaches. Empty for a
// printer with fewer than two nozzle areas or no strip of its own.
ArrangePolygons nozzle_reach_blockers(const ExtruderAreas &areas, int num_beds, coord_t inflation = 0);

// The same option done by shrinking the bed instead: `bed` becomes its part every nozzle reaches
// (ExtruderAreas::shared) when that is one polygon, which is how the H2D / H2C / X2D strips are,
// and the packer then fills and centres on exactly that part as it does on a whole bed. As fixed
// items the strips switch the packer to growing the pile around the bed centre, which left a
// column short of the free width with a single stray object in it. Returns false, and leaves `bed`
// as it is, when there is nothing to clip or the result is not one polygon (use the blockers then).
// `grow` (scaled): how far the arrange grew the bed past its edges (printing by object, the items' inflation, half the
// clearance, may hang over the edge: update_arrange_params). The reach is grown as much, so the clip keeps that room;
// without it the by-object growth was lost at the strips' edges and a column of copies fell onto the next plate.
bool clip_bed_to_nozzle_reach(Points &bed, const ExtruderAreas &areas, coord_t grow = 0);

inline void arrange(ArrangePolygons &items, const Points &bed, const ArrangeParams &params = {}) { arrange(items, {}, bed, params); }
inline void arrange(ArrangePolygons &items, const BoundingBox &bed, const ArrangeParams &params = {}) { arrange(items, {}, bed, params); }
inline void arrange(ArrangePolygons &items, const CircleBed &bed, const ArrangeParams &params = {}) { arrange(items, {}, bed, params); }
inline void arrange(ArrangePolygons &items, const Polygon &bed, const ArrangeParams &params = {}) { arrange(items, {}, bed, params); }
inline void arrange(ArrangePolygons &items, const InfiniteBed &bed, const ArrangeParams &params = {}) { arrange(items, {}, bed, params); }

// A bounding box turned by an angle is the same box half a turn further: the angle in (-PI/2, PI/2] that gives it.
double least_turn_of_box_rotation(double angle);

}} // namespace Slic3r::arrangement

#endif // MODELARRANGE_HPP
