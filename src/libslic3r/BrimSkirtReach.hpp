#ifndef slic3r_BrimSkirtReach_hpp_
#define slic3r_BrimSkirtReach_hpp_

// Brims and skirts of a dual-nozzle Bambu printer (H2D / H2D Pro / H2C / X2D), laid by a nozzle that reaches them.
// Each nozzle reaches only part of the bed (ExtruderAreas.hpp). The objects themselves steer the automatic filament map
// (PrintObject::detect_extruder_geometric_unprintables); the brim and the skirt stand outside the objects, so a nozzle
// that reaches an object need not reach them.
// - Brim: an automatic map is made again when no filament that may lay a brim is on a nozzle that reaches it
//   (brim_reach_demands(), ToolOrdering); what still sticks out is cut to the reach of the nozzle that lays it. That
//   cut is Bambu Studio's idea (outer_inner_brim_area(), v02.09.02.65, AGPL-3.0); here it is made at export, where the
//   nozzle is known, and said in a notice.
// - Skirt: laid by the first filament of the layer whose nozzle reaches all of it (skirt_layer_filament()); when a layer
//   has none, the skirt is laid per object (Print::_make_skirt), and a per-object skirt no nozzle reaches is cut.
// The skirt rules and the cut also run on a printer whose filaments keep their own tool (Sovol M1D), and there in Copy and
// Mirror for the part of the bed the mode keeps free (Print::fixed_tool_areas()).
// Design: tests/design_h2d_reach_and_nozzle_size.md, sections 5 and 6.

#include "ExPolygon.hpp"
#include "ObjectID.hpp"
#include "Point.hpp"
#include "Polygon.hpp"
#include "Polyline.hpp"

#include <cstddef>
#include <vector>

namespace Slic3r {

class ExtrusionEntity;
class ExtrusionEntityCollection;
class LayerTools;
class Print;

// How far outside its nozzle's area a line may lie before it counts as out of reach, mm: the slack the pre-slice check
// gives an object on the edge of a nozzle's area (footprint_within()).
constexpr double BRIM_SKIRT_REACH_TOLERANCE = 0.1;

// What each nozzle reaches, in plate-grid coordinates (where Print keeps the skirt and the brims). Empty, and then
// every nozzle reaches everything, unless the printer is a dual-nozzle Bambu printer with a strip only one nozzle
// reaches, or one with Print::fixed_tool_areas(). Also empty for the two calibration plates that write their own lines.
class NozzleReach
{
public:
    NozzleReach() = default;
    explicit NozzleReach(const Print &print);
    // For the tests and the constructor above: one area per nozzle.
    explicit NozzleReach(std::vector<Polygons> areas);

    bool            empty() const { return m_areas.empty(); }
    size_t          count() const { return m_areas.size(); }
    const Polygons &area(int nozzle) const { return m_areas[size_t(nozzle)]; }

    // No point lies further outside the nozzle's area than the tolerance. True for a nozzle that is not known.
    bool reaches(int nozzle, const Points &points) const;
    bool reaches(int nozzle, const ExtrusionEntity &entity) const;
    // The lines makeBrimInfill() lays in `area` start half a line inside its edge; `line_spacing` is scaled.
    bool reaches_brim(int nozzle, const ExPolygons &area, float line_spacing) const;

private:
    std::vector<Polygons> m_areas;
    // m_areas grown by the tolerance.
    std::vector<Polygons> m_roomy;
};

// The nozzle (0-based) that prints `filament` (0-based) on this layer: the filament's own tool on a printer with fixed
// tools, else the filament grouping's, else the filament map's.
// -1 when neither says.
int nozzle_of_filament(const Print &print, unsigned int filament, int layer_index);

// The parts of `path` inside `area` for a line of the given scaled width: the line's edge ends at the edge of the area.
// A closed path is cut as a closed path.
Polylines cut_line_to_area(const Polyline &path, const Polygons &area, float line_width);

// Which filament lays a skirt round the whole plate on one layer.
struct SkirtLayerFilament
{
    // The skirt goes down on the turn of the layer's first filament, before that tool change, so with the filament
    // loaded when the layer starts. False: `filament` lays it instead, after its own tool change.
    bool         as_planned = true;
    unsigned int filament   = 0;
    // False: no nozzle of this layer reaches all of it.
    bool         reached    = true;
};
// `order`: the layer's filaments in the order they print; `loaded`: the filament loaded when the layer starts, or -1.
// The loops from `first_loop` on are the ones this layer lays.
SkirtLayerFilament skirt_layer_filament(const Print &print, const NozzleReach &reach, const ExtrusionEntityCollection &skirt, size_t first_loop,
                                        const std::vector<unsigned int> &order, int loaded, int layer_index);

// What the brim of one copy, or the free support of one object, asks of the filament map on a plate that is being grouped.
struct ReachDemand
{
    ObjectID                  object;
    // Free support (ToolOrdering::support_reach_demands()) instead of a brim, and the layers that ask the same.
    bool                      support = false;
    size_t                    layers  = 1;
    // Per nozzle: reaches all of it.
    std::vector<bool>         reached_by;
    // Brim: the object's own first layer filaments (the chosen brim filament instead), 0-based.
    std::vector<unsigned int> own;
    // Every filament that may turn out to print it, 0-based; for support in the order they are tried. Never too few: it
    // counts as out of reach only when none of these is on a nozzle that reaches it.
    std::vector<unsigned int> may_lay;

    bool met(const std::vector<int> &filament_to_nozzle) const;
    // The same object's brim within reach of the same nozzles: a map steered by the one suits the other.
    bool operator==(const ReachDemand &other) const { return object == other.object && reached_by == other.reached_by; }
};
// The brims at least one nozzle does not reach, as make_brim() would lay them without the prime tower: when the filaments
// are grouped it is not made yet, and a brim it cuts in one nozzle's strip stands beside a tower that already ties every
// filament to that nozzle. Empty for a plate without one, at the cost of a bounding box per copy. `first_layer`: the
// plate's first layer, being ordered.
std::vector<ReachDemand> brim_reach_demands(const Print &print, const LayerTools &first_layer);

} // namespace Slic3r

#endif // slic3r_BrimSkirtReach_hpp_
