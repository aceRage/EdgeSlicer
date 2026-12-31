#pragma once

#include <optional>
#include <vector>

#include "../BoundingBox.hpp"
#include "../Point.hpp"
#include "../Polygon.hpp"
#include "../PrintConfig.hpp" // WipeTowerType

namespace Slic3r {

class ConfigBase;

// Pre-slice footprint of the wipe tower, shared by validation (Print), the GUI's placement
// clamp/preview/arrange and the CLI placement. The arithmetic is shared; the inputs below are
// not, so a change to how one caller derives them has to be mirrored in the others.
struct WipeTowerFootprint
{
    double width      = 0.; // effective width: for a rib wall the box around the ribs, not prime_tower_width
    double depth      = 0.; // 0 when these inputs imply no tower
    double height     = 0.; // tallest object; drives the stability floor and the auto brim
    double brim_width = 0.; // printed width: auto (-1) resolved by height, laid in whole loops; at least the
                            // tower interface run-in reserve (TowerInterface::run_in_reserve()); for a rib wall
                            // without the fillet as far as the brim reaches past the ribs' square corners
};

// Which planner builds the tower: Bambu Lab printers always get Type1, the rest follow
// wipe_tower_type. The rule Print::wipe_tower_type() and the CLI apply, read off the config so
// the GUI and CLI placement can resolve it without a Print.
WipeTowerType resolve_wipe_tower_type(const ConfigBase &config);

// wipe_tower_rotation_angle as the tower is generated, in degrees: 0 for Type1. Only WipeTower2
// rotates (as in OrcaSlicer, which shows the option for it alone); Print::apply clears the angle
// for the Bambu Lab tower, and the GUI preview, clamp and Rotate tool read it from here.
double wipe_tower_rotation_deg(const ConfigBase &config);

// Extents, relative to the tower's anchor (its front left body corner, wipe_tower_x / wipe_tower_y),
// of the box [-margin, width + margin] x [-margin, depth + margin] turned by angle_deg about that
// anchor: the room a rotated tower and its brim need around the anchor. Exact box at angle 0.
BoundingBoxf wipe_tower_rotated_extents(double width, double depth, double margin, double angle_deg);

// First-layer outline of an estimated tower in tower-local scaled coordinates, brim excluded:
// the body box, or for a Type2 cone wall the box unioned with the cone's base. The preview,
// the placement margin and validation all take the outline from here so they cannot disagree
// about whether a cone exists.
Polygon estimate_wipe_tower_first_layer_outline(const ConfigBase &config, WipeTowerType tower_type, double width, double depth, double height);

// filament_ids:  0-based filaments purged on the plate. The config cannot see custom G-code tool
//                changes, so ids derived from the model must include them
//                (Print::extruders(true)) or a real tower is sized as if it were never built.
// layer_height:  thinnest layer the objects are sliced at. The first layer is folded in here.
//
// A raft is deliberately not a reason: normalize_fdm_2 clears enable_prime_tower for a plate
// purging one filament unless smooth timelapse or wrapping detection is on.
// plate_tower:   false for a per-object (copy's) tower, which never takes the flush (flush_into_prime_tower, D7).
// purge_factor:  mixed layer heights (mixed_layering_purge_factor() below): how many times as much the worst tower layer
//                purges as the estimate's one set of tool changes per layer. 1 leaves the estimate exactly as it was.
WipeTowerFootprint estimate_wipe_tower_footprint(const ConfigBase                &config,
                                                 WipeTowerType                    tower_type,
                                                 const std::vector<unsigned int> &filament_ids,
                                                 double                           layer_height,
                                                 double                           max_object_height,
                                                 bool                             plate_tower  = true,
                                                 double                           purge_factor = 1.);

// Mixed layer heights with a prime tower (design_mixed_layer_heights_tower.md, PR 2): one object of the plate as the
// pre-slice estimate sees it.
struct MixedLayeringObject
{
    double                    layer_height = 0.; // the object's layer_height
    double                    height       = 0.; // its top (mm above the bed)
    std::vector<unsigned int> filaments;         // 0-based filaments it prints with, support included
    // PR 3: the print_z of the layers it prints, ascending, when it has a variable layer height profile or height range
    // modifiers (planned_object_layering()). Empty: the first layer, then layer_height up to its top.
    std::vector<double>       layer_zs;
    // PR 3: its layer height profile (PrintObject::update_layer_height_profile()), for every object of a plate where one
    // has a variable layer height profile or height range modifiers; empty otherwise. Only for mixed_layering_differs().
    // An object left empty on such a plate counts as {0, layer_height, height, layer_height}.
    std::vector<double>       profile;
    // Shared tool pass S3 (mixed_layering_shared_estimate()): each instance's footprint (the model's convex hull, scaled,
    // in the frame of the tower position passed there), and whether the object prints supports or a raft. Filled only
    // on a plate whose layering differs.
    Polygons                  hulls;
    bool                      supports = false;
};

// Whether the objects' layering differs: mixed_layering_differs() (MixedLayeringTower.hpp) on their layer_height and,
// when one has a profile, their profiles. The same test as Print::wipe_tower_mixed_layering() makes, so the estimate
// takes the mixed path exactly on the plates Print treats as mixed.
bool mixed_layering_heights_differ(const std::vector<MixedLayeringObject> &objects);

// Mixed layer heights with a prime tower: on a plate whose objects have different layer heights the tower follows the
// finest object's layers, and another object's layer between two tower layers purges its tool changes on the tower layer
// below (ToolOrdering::fill_wipe_tower_partitions()), so a tower layer can hold several layers' tool changes. This
// replays that rule before slicing on the objects' layer grids: the layers each object prints (the first layer, then its
// own height up to its top, as generate_object_layers() makes them), merged as the tool ordering merges them; the tool
// changes each layer can make (one per filament of its objects, less one when the layer before it certainly ends on one
// of them); and the tower layers they purge on (finest height, floored at the printer's minimum layer height, capped at
// the nozzle maximum). The rule is mixed_layering_tower_joins() (MixedLayeringTower.hpp), the one ToolOrdering uses.
// PR 3: objects with layer_zs print those layers, and when any object has them the threshold is local
// (MixedLayeringLocalHeight), as ToolOrdering takes it on such a plate.
// Returns the worst tower layer's tool changes per mm of tower layer height, over the same for the plate with every
// object at the finest height, which is the plate estimate_wipe_tower_footprint() sizes. At least 1; exactly 1 when the
// objects share one layer height (or there are fewer than two). Not replayed: Precise Z, supports on their own layers,
// custom G-code tool changes.
// Shared tool pass S3 (`shared_pass`): the replay groups the layers as ToolOrdering::plan_shared_pass() would with every
// pair of objects allowed to share (mixed_layering_shared_groups()), when that saves tool changes by its model; the
// tower layers then hold the groups. Ask for it only after mixed_layering_shared_estimate() said yes.
double mixed_layering_purge_factor(const ConfigBase &config, const std::vector<MixedLayeringObject> &objects, bool shared_pass = false);

// Shared tool pass S3: whether the pre-slice estimate may assume the groups (the purge factor with `shared_pass`). The
// slice must be sure to make every group the replay makes, or the box would be smaller than the tower: one Z left out
// purges on the tower layer below and that layer is the worst again. Yes only when mixed_layering_shared_pass is on, no
// skirt is taller than one layer and there is no draft shield (decision 14), the printer may share passes (decision 9,
// mixed_layering_shared_printer_allows()), the plate has no custom G-code at a height, no object prints supports or a
// raft (their outline and their own Zs are not known before slicing), every two objects have a filament in common and
// footprints at least the clearance apart, and every object is that far from `tower` (empty: no tower). The model's
// footprints are tested with 1 mm more than the slice tests its sliced outlines with. `tower` is the box PR 3's
// estimate places, which the slice also tests the tower clearance against (never smaller than the shared box).
bool mixed_layering_shared_estimate(const ConfigBase &config, const std::vector<MixedLayeringObject> &objects, bool bambu,
                                    bool custom_gcode, const Polygon &tower);

// Decision 9 for a printer config: one nozzle (single-extruder multi-material counts as one), a Bambu Lab printer, or a
// tool changer known to park its idle tools (the Snapmaker U1 family, the Prusa XL). The one test of
// ToolOrdering::plan_shared_pass() and of the estimate.
bool mixed_layering_shared_printer_allows(const ConfigBase &config, bool bambu);

// From the same replay: the tool changes made on layers that purge on the tower layer below (0 when the objects share
// one layer height). The slicing note counts the real ones after slicing; this is for tests.
size_t mixed_layering_joined_changes(const ConfigBase &config, const std::vector<MixedLayeringObject> &objects);

// The tower's first-layer footprint, brim included, at plate position `pos` (its front left corner,
// wipe_tower_x / wipe_tower_y), rotated by wipe_tower_rotation_angle: the polygon Print::validate()
// tests against the bed exclusion area.
Polygon placed_wipe_tower_footprint(const ConfigBase &config, const WipeTowerFootprint &footprint, const Vec2d &pos);

// System placement of a tower that would sit on the bed exclusion area. A stored or default position
// whose footprint misses `excluded` is left alone (nullopt), so G-code that slices today is unchanged.
// Otherwise the first clear one of: `preferred` (the GUI's default corner) clamped
// WIPE_TOWER_AUTO_MARGIN + brim inside the bed - the clamp of
// PartPlateList::set_default_wipe_tower_pos_for_plate - then the bed's four corners at that margin.
// nullopt when every candidate is blocked too, leaving validation to report it.
// bed_size: plate width and depth; excluded: bed_exclude_area in plate coordinates.
std::optional<Vec2d> wipe_tower_position_clear_of_exclusion(const ConfigBase         &config,
                                                            const WipeTowerFootprint &footprint,
                                                            const Polygons           &excluded,
                                                            const Vec2d              &bed_size,
                                                            const Vec2d              &preferred,
                                                            const Vec2d              &current);

// Orca #16728: where to put a tower whose saved position no longer fits: of the anchors (the tower's
// position) inside `anchor_bounds`, the one nearest `target` whose `footprint` touches none of
// the `obstacles`. `footprint` is relative to the anchor, brim included; an obstacle is taken
// as its convex hull. Empty when every anchor in bounds meets an obstacle. All coordinates scaled.
std::optional<Point> nearest_clear_wipe_tower_anchor(const BoundingBox &anchor_bounds, const Polygon &footprint,
                                                     const Polygons &obstacles, const Point &target);

} // namespace Slic3r
