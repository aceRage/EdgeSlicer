#ifndef slic3r_GCode_MinLayerTimePause_hpp_
#define slic3r_GCode_MinLayerTimePause_hpp_

// Edge: minimum layer time pause (process option min_layer_time_pause).
//
// The filament's cooling slowdown stretches a short layer only down to its minimum print speed, so a very
// small layer (the tip of a thin spike) can still finish too early. With min_layer_time_pause > 0, the
// G-code generator ends every eligible layer with a park-and-return block between the markers below; the
// CoolingBuffer, which knows the layer time after its slowdown, either fills the dwell (G4 P<ms> for the
// time still missing) or removes the block. The block leaves the writer state as it found it, so removing it
// leaves the G-code as it would have been without it.

#include "../libslic3r.h"
#include "../BoundingBox.hpp"
#include "../Polygon.hpp"
#include "../PrintConfig.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Slic3r {
namespace MinLayerTimePause {

// "<START> <target seconds>" opens the block, <DWELL> stands where the G4 goes, <END> closes it.
// They never reach the exported G-code.
inline constexpr const char *START_TAG = ";_MIN_LAYER_TIME_PAUSE_START";
inline constexpr const char *DWELL_TAG = ";_MIN_LAYER_TIME_PAUSE_DWELL";
inline constexpr const char *END_TAG   = ";_MIN_LAYER_TIME_PAUSE_END";
// Comment written before the G4 of a pause that was kept, for tools reading the G-code.
inline constexpr const char *COMMENT_TAG = ";MIN_LAYER_TIME_PAUSE";
// A shortfall below this is not worth a park-and-return.
inline constexpr float MIN_PAUSE_S = 0.5f;

// Clearance kept from objects, the prime tower and excluded areas, and from the bed edge.
inline constexpr double OBJECT_MARGIN = 10.;
inline constexpr double EDGE_MARGIN   = 5.;

// What the park position is chosen from, in bed coordinates (mm).
struct Sites
{
    BoundingBoxf               bed;            // bounding box of the printable area
    Polygon                    bed_polygon;    // printable area (scaled); empty: the box alone
    std::vector<BoundingBoxf>  objects;        // footprint of every object instance
    std::optional<BoundingBoxf> tower;         // prime tower footprint (brim included)
    std::vector<BoundingBoxf>  exclusions;     // bed_exclude_area
    // Per-object prime towers: the index in `objects` of the copy each stands beside, and its footprint. Only
    // wait_point_beside() looks at them.
    std::vector<std::pair<size_t, BoundingBoxf>> object_towers;
};

// Where to park. `from` is the head position. `current_object` is the footprint of the object printed now
// when printing by object, else null: then "away" stays beside that object, as finished objects may be
// taller than the head. `reachable` tells whether the active extruder reaches a point (null: everywhere).
// Empty when no free spot was found.
std::optional<Vec2d> park_point(const Sites &sites, MinLayerTimePausePark mode, const Vec2d &custom, const Vec2d &from,
                                const BoundingBoxf *current_object, const std::function<bool(const Vec2d &)> &reachable);

// Edge (consistent layer time PR 3, wait "over the prime tower"): the middle of the prime tower's footprint, so
// what oozes during the wait falls on the tower. Empty without a tower, or when the middle is off the bed or out of
// the active extruder's reach (the caller then parks away from the print).
std::optional<Vec2d> tower_wait_point(const Sites &sites, const std::function<bool(const Vec2d &)> &reachable);

// Edge (consistent layer time, wait only): printing by object, the wait beside objects[current]: the nearest free point
// round it that keeps the other copies and their prime towers `head_clearance` away (a finished copy may stand taller
// than the head), else the free point furthest from them. Empty when no point round it is free.
std::optional<Vec2d> wait_point_beside(const Sites &sites, size_t current, double head_clearance, const Vec2d &from,
                                       const std::function<bool(const Vec2d &)> &reachable);

// Edge (consistent layer time PR 3): the comment written before the G4 of a consistent layer time wait.
inline constexpr const char *WAIT_COMMENT_TAG = ";CONSISTENT_LAYER_TIME_WAIT";

// The G-code that stands for DWELL_TAG in a consistent layer time wait of `seconds`: the comment and the G4.
// The comment alone when the wait rounds to 0 ms (the park and return moves alone bring the layer to its target).
std::string wait_gcode(float seconds);

// The G-code that stands for DWELL_TAG when the layer took `layer_time` seconds of `target`: the comment
// and G4 for the shortfall, or empty when there is none worth stopping for (the caller drops the block).
std::string dwell_gcode(float target, float layer_time);

// Edge (consistent layer time, wait only): a START_TAG line may go on with " WAIT <tolerance>": the block is then the
// mode's own on a print it cannot even out the speeds of. The CoolingBuffer treats the layer as with the mode off, then
// writes short_layer_wait_gcode() for DWELL_TAG.
inline constexpr const char *WAIT_ARG = " WAIT ";
// The tolerance of a START_TAG line, or -1 when it is a minimum layer time pause's.
float parse_wait_tolerance(std::string_view start_line);
// The comment and the G4 for the time a layer of `layer_time` seconds lacks of `target`, as dwell_gcode() counts it. Empty
// when the layer is within `tolerance` of the target (and not under `floor`, its filaments' minimum layer time), or the
// shortfall is under MIN_PAUSE_S.
std::string short_layer_wait_gcode(float target, float tolerance, float floor, float layer_time);

// Edge (consistent layer time PR 5, design D10): a wait spent as a slow travel back and forth with no extrusion (the
// U1 tower pre-cool's travel, WipeTower2::precool_travel_moves(), whose maths this is). `passes` (even, 2 to
// max_passes) runs of `length` mm take `seconds` at `feedrate` (mm/min), at most max_speed (mm/s) unless two runs
// need more.
struct Shuttle
{
    int   passes;
    float feedrate;
};
inline Shuttle shuttle(float seconds, float length, float max_speed_mm_s, int max_passes = 20)
{
    const float max_speed = std::max(1.f, max_speed_mm_s); // mm/s
    int         passes    = 2 * int(std::floor(seconds * max_speed / (2.f * length)));
    passes                = std::clamp(passes, 2, max_passes);
    return { passes, float(passes) * length / seconds * 60.f }; // mm/min, total time = seconds
}

// The DWELL_TAG line of a wait over the time tower that may shuttle: "<DWELL_TAG> <SHUTTLE_ARG> x0 y0 x1 y1 v", the
// head at (x0, y0) (bed coordinates, mm), the far end (x1, y1) at most, v the top speed (mm/s).
inline constexpr const char *SHUTTLE_ARG = "SHUTTLE";
struct ShuttleSpan
{
    Vec2d from;
    Vec2d to;
    float max_speed;
};
// The span of a DWELL_TAG line (the whole line, with or without its newline); empty for a plain one.
std::optional<ShuttleSpan> parse_shuttle_span(std::string_view dwell_line);
// What stands for the DWELL_TAG line of `span` in a wait of `seconds`: the comment and the shuttle's travel moves (no
// E, no temperature command), ending at span.from. Empty when the span is too short to shuttle (under 1 mm for the
// time): the caller then writes wait_gcode() instead.
std::string shuttle_wait_gcode(const ShuttleSpan &span, float seconds);

// Edge (consistent layer time PR 8, design 6.4, D12): the nozzle temperature dip of a long wait over the time tower.
// The nozzle is set to `low` when the wait starts and back to `print` `lead` seconds before it ends (the dip over the
// printer's hotend_heating_rate), with M104 only: never a firmware wait, which the time estimate could not see. Only in
// a wait of at least `min_wait` seconds (the setting, and never shorter than the time to cool down and heat back up at
// the printer's rates). `tool`: the T (P on RepRapFirmware) the temperature lines name, -1 for none.
// The DWELL tag line carries it after any SHUTTLE span: "<DWELL_TAG> [SHUTTLE ...] DIP low print lead min_wait tool".
inline constexpr const char *DIP_ARG = "DIP";
// The comments of the two temperature lines (never "cooldown", which GCodeProcessor reads as a tool's idle cool-down).
inline constexpr const char *DIP_DOWN_COMMENT = "consistent layer time dip";
inline constexpr const char *DIP_UP_COMMENT   = "consistent layer time reheat";
struct Dip
{
    int   low      = 0;
    int   print    = 0;
    float lead     = 0.f;
    float min_wait = 0.f;
    int   tool     = -1;
};
// " DIP low print lead min_wait tool", to append to a DWELL tag line.
std::string dip_args(const Dip &dip);
// The dip of a DWELL tag line (the whole line, with or without its newline); empty when it has none.
std::optional<Dip> parse_dip(std::string_view dwell_line);

// What stands for the DWELL_TAG line of a consistent layer time wait of `seconds`: the shuttle over the time tower when
// there is a span and it is long enough (shuttle_wait_gcode()), else the G4 (wait_gcode()). With a dip and a wait of at
// least its min_wait, the same wait in two parts with the temperature lines around the first: "M400", the dip's M104,
// the first part (seconds - lead), "M400", the M104 back to the print temperature, the second part (lead). The parts take
// the same time as the wait (the G4 milliseconds add up to the wait's; a shuttle part ends where it started).
std::string wait_dwell_gcode(const std::optional<ShuttleSpan> &span, const std::optional<Dip> &dip, float seconds, GCodeFlavor flavor);

} // namespace MinLayerTimePause
} // namespace Slic3r

#endif // slic3r_GCode_MinLayerTimePause_hpp_
