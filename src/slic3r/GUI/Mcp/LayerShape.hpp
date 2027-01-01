#pragma once

#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Surface.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {
class Layer;
class SupportLayer;
}

namespace Slic3r { namespace GUI { namespace Mcp {

// Edge, the MCP port (mcp gaps 23): what get_layer_shape says of one layer of a sliced object. Not in OrcaSlicer (#17819).
// It only reads layers it is given, so it is tested without the app. Whether they may be read (nothing slices, the slice
// is of the project as it is) is the command's business (Tools/PreviewTools.cpp).
//
// The layers of a PrintObject are in the object's own coordinates, rotated and scaled as it stands on the plate; `shift`
// (PrintInstance::shift_without_plate_offset()) moves them to where one copy stands. What comes out is millimetres on the
// plate, as in its G-code.

// One line the nozzle draws: paths of one role behind each other. A wall loop that is partly overhang is two of them.
struct ShapeLine
{
    ExtrusionRole                     role = erNone;
    std::vector<const ExtrusionPath*> pieces;
};

struct ShapeSurface
{
    SurfaceType      type = stInternal;
    const ExPolygon* area = nullptr;
};

// One layer, by pointers into it: for as long as the layer lives.
struct LayerGeometry
{
    const ExPolygons*         outline = nullptr;
    const ExPolygons*         above   = nullptr; // the outline of the object's next layer; nullptr on its last
    const ExPolygons*         below   = nullptr; // of the one before; nullptr on its first
    std::vector<ShapeSurface> surfaces;
    std::vector<ShapeLine>    lines;
    Point                     shift{0, 0};
};

struct LayerShapeQuery
{
    bool                  surfaces   = false;
    bool                  lines      = false;
    bool                  points     = false; // the coordinates of what is asked for
    bool                  outline    = true;  // with `points`: those of the outline too
    std::size_t           max_points = 500;
    std::set<std::string> only;               // surface types and line roles by name; empty: all of them
    std::vector<Vec2d>    at;                 // millimetres on the plate
};

inline constexpr std::size_t kLayerShapeDefaultPoints = 500;
inline constexpr std::size_t kLayerShapeMaxPoints     = 5000; // coordinates of one reply, about 90 KB
inline constexpr std::size_t kLayerShapeMaxAreas      = 100;  // islands and holes listed one by one, of the outline and of each surface type
inline constexpr std::size_t kLayerShapeMaxAt         = 100;
inline constexpr double      kLayerShapeMaxCoordinate = 10000.; // mm

// "top", "bottom", "bottom_bridge", "sparse", "internal_solid", ...: every SurfaceType has one.
const char* surface_type_name(SurfaceType type);
// Every name `only` can hold: the surface types, then the roles as the G-code names them ("Outer wall").
std::vector<std::string> layer_shape_names();

// The lines of an entity, collections opened. Paths that extrude nothing are left out.
void append_shape_lines(const ExtrusionEntity& entity, std::vector<ShapeLine>& out);
// `supports`: the object's support layers printed at this height, whose lines count too.
LayerGeometry layer_geometry(const Layer& layer, const std::vector<const SupportLayer*>& supports, const Point& shift);

// The layer (0-based) a height above the bed belongs to: above the layer's bottom, up to and with its top; the bed itself
// is the first layer's. nullopt between two layers, below the first and over the last. `bounds` are bottom and top of
// each layer, from the lowest on.
std::optional<std::size_t> layer_at_height(const std::vector<std::pair<double, double>>& bounds, double z);

nlohmann::json layer_shape_json(const LayerGeometry& layer, const LayerShapeQuery& query);

}}} // namespace Slic3r::GUI::Mcp
