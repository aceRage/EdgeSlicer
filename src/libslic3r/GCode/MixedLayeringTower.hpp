#pragma once

#include "../Polygon.hpp"

#include <cstddef>
#include <functional>
#include <utility>
#include <vector>

namespace Slic3r {

class ConfigBase;

// Mixed layer heights with a prime tower (tests/design_mixed_layer_heights_tower.md 3.1, PR 1 and PR 3; ladder L1 of
// tests/design_mixed_layer_tower_ladder.md): which layers of a plate tower over objects of different layering start a
// tower layer of their own and which join the tower layer below (their tool changes then purge there, at that layer's Z
// and height).
//
// One implementation for both users, so they cannot drift apart:
// - ToolOrdering::fill_wipe_tower_partitions() on the sliced layers of a plate Print::wipe_tower_mixed_layering() accepted;
// - the pre-slice replay of WipeTowerEstimate.cpp (mixed_layering_purge_factor()) on the layers the objects will print.
// Both take their limits from mixed_layering_tower_params(), their tower layers (joins, tower Z and height) from
// mixed_layering_tower_ladder(), and the estimate its depth from mixed_layering_depth_measure(). A smarter tower layer
// choice (the ladder search, a shared tool pass) replaces mixed_layering_tower_ladder() and adds what it needs to
// MixedLayeringTowerParams / MixedLayeringTowerLayer; neither caller changes its rule.

// Whether a plate's objects differ in layering: the one test of Print (wipe_tower_mixed_layering(), the tower checks) and
// of the pre-slice estimate (mixed_layering_heights_differ()), so both always agree on which plates are mixed.
// - layer_heights: each object's layer_height. Two differ by more than EPSILON (PR 1, the old refusal), or
// - profiles: each object's layer height profile (PrintObject::update_layer_height_profile()), given for every object
//   when one of them has a variable layer height profile or height range modifiers, else empty (PR 3). They differ when
//   an object's profile differs from the tallest object's, element by element over the shorter of the two (within
//   0.5 * EPSILON): the comparison of the old "same variable layer height" refusal, so a short object whose profile is a
//   prefix of a tall one's is the same.
bool mixed_layering_differs(const std::vector<double> &layer_heights, const std::vector<std::vector<double>> &profiles);

// Local T (PR 3): the thinnest layer, at a Z, of the objects that print a layer spanning it. On a plate with a variable
// layer height profile the threshold follows it: where a fine object's layers get thicker or it ends, the tower follows
// the finest of the layers still printing. An object counts from the bottom of its first layer to its top layer.
class MixedLayeringLocalHeight
{
public:
    // One object: the Z its first layer starts from and its layers' print_z, ascending.
    void   add_object(double bottom, std::vector<double> print_zs);
    bool   empty() const { return m_objects.empty(); }
    // The thinnest layer (print_z less the layer below's, or the bottom) among the objects' layers whose span (bottom,
    // top] holds z (within EPSILON); 0 when no object prints there.
    double at(double z) const;

private:
    std::vector<std::pair<double, std::vector<double>>> m_objects;
};

// The printer's limits on a tower layer, as ToolOrdering has always taken them (calc_min_layer_height() /
// calc_max_layer_height()): the thinnest min_layer_height of the nozzles (0 without nozzles; 0.07 per nozzle when the
// config has no min_layer_height), and the thinnest max_layer_height of the nozzles (0 there means 0.75 x the nozzle
// diameter; unbounded without nozzles), raised to the coarsest object layer height (Prusa's GH #3919 hack).
double tower_min_layer_height(const ConfigBase &config);
double tower_max_layer_height(const ConfigBase &config, double coarsest_layer_height);

// Everything the join rule reads besides the layers. Built by mixed_layering_tower_params().
struct MixedLayeringTowerParams
{
    double                   min_tower_height = 0.; // the floor: a gap under it always joins (Precise Z slivers)
    double                   max_layer_height = 0.; // the cap: no join makes the next tower layer thicker than this
    double                   finest           = 0.; // plate-wide T: the finest object layer height; 0 = mixed layering off
    MixedLayeringLocalHeight local;                 // PR 3: T per Z over variable layer heights; empty = `finest` everywhere
    // For the depth measure (mixed_layering_depth_measure()); the ladder search (L3) fills them from the flush matrix or the
    // prime volume and the tower's material blocks. Empty: every tool change weighs 1 and all share one block, so the
    // measure is the worst tool changes per mm of tower layer height (PR 2's measure).
    size_t                   filaments = 0;         // n: purge_volume is n x n, category has n entries
    std::vector<double>      purge_volume;          // [from * n + to]: nominal volume a change purges (mm3)
    std::vector<int>         category;              // per filament: the tower block its purges go to (the new filament's)

    bool   on() const { return finest > 0.; }
    // T at z: a printing layer less than max(min_tower_height, this) above the tower layer below joins it (cap aside).
    double join_below(double z) const { return local.empty() ? finest : local.at(z); }
};

// The one params builder: floor and cap from the printer config (tower_min_layer_height() floored at 1 um,
// tower_max_layer_height()), T from the plate's finest object layer height, and the local T when objects print their
// own layers. Volumes and categories stay empty until the ladder search needs them.
MixedLayeringTowerParams mixed_layering_tower_params(const ConfigBase &config, double finest, double coarsest,
                                                     MixedLayeringLocalHeight local = MixedLayeringLocalHeight());

// One tool change: the filament unloaded and the one loaded (0-based). The shared tool pass (S1) adds the object that
// makes it here.
struct MixedLayeringToolChange
{
    unsigned int from = 0;
    unsigned int to   = 0;
};

// A layer that gets a tower layer (LayerTools::has_wipe_tower), in Z order.
struct MixedLayeringTowerLayer
{
    double                               z       = 0.;   // print_z
    bool                                 prints  = true; // it prints: only such a layer joins, and only such a layer bounds the cap
    size_t                               changes = 0;    // tool changes made on it
    std::vector<MixedLayeringToolChange> tool_changes;   // which ones, when known (the slice); empty: only the count (the estimate)
};

// The tower layers chosen for the layers, per input layer: whether it joins the tower layer below, and the Z and height
// of the tower layer it purges on (its own when it starts one; the height of a tower layer is its Z less the previous
// tower layer's, the first one's its Z). Plus the tool changes made on joined layers.
struct MixedLayeringTowerLadder
{
    std::vector<char>   joins;
    std::vector<double> tower_z;
    std::vector<double> tower_height;
    size_t              joined_changes = 0;
};

// The join rule. A layer joins the tower layer below (its tool changes purge there) or starts its own; the first layer
// never joins.
// - Floor: a printing layer less than min_tower_height above the tower layer below always joins.
// - Threshold: a printing layer less than max(min_tower_height, join_below(z)) above it joins, unless
// - Cap: the next printing layer would then be more than max_layer_height above that tower layer. The floor wins over the
//   cap, so the worst overshoot is under min_tower_height.
// A gap is measured from the tower layer below (the Z the joined purges print at), within EPSILON.
// Pure and deterministic: fill_wipe_tower_partitions() runs several times per slice and must get one answer.
MixedLayeringTowerLadder mixed_layering_tower_ladder(const std::vector<MixedLayeringTowerLayer> &layers, const MixedLayeringTowerParams &params);
// Only the joins of mixed_layering_tower_ladder().
std::vector<char> mixed_layering_tower_joins(const std::vector<MixedLayeringTowerLayer> &layers, const MixedLayeringTowerParams &params);

// The depth measure of a ladder (design 3.1): per tower block (category), the worst tower layer's purge volume over its
// height, summed over the blocks. Both tower generators make each block as deep as its deepest layer, so this is the
// tower depth up to row rounding and walls. A layer's purges count with their volumes and blocks when tool_changes is
// filled, else as `changes` of volume 1 in block 0. Tower layers of no height (within EPSILON) are left out. With
// params' volumes and categories empty this is PR 2's worst tool changes per mm of tower layer height.
double mixed_layering_depth_measure(const std::vector<MixedLayeringTowerLayer> &layers, const MixedLayeringTowerLadder &ladder,
                                    const MixedLayeringTowerParams &params);

// Ladder L2 (D10): the layer heights that would share every tool change. Objects whose layer heights are whole multiples
// of the finest one print on the finest object's grid, so nothing joins and no tool change is extra.
// For each distinct height that is not a whole multiple of the finest (within EPSILON), the nearest whole multiple of the
// finest within [min_layer_height, max_layer_height] (a tie goes to the thicker one, which keeps more of the speed the
// coarse height was chosen for). The multiple may be the finest height itself. Returns {height, suggestion} pairs,
// ascending; empty when every height already is a multiple, or when one of them has no multiple within the limits (a hint
// for some objects only would not share every change). Heights within EPSILON of each other count once.
std::vector<std::pair<double, double>> mixed_layering_whole_multiples(std::vector<double> heights, double min_layer_height,
                                                                      double max_layer_height);

// The limits mixed_layering_whole_multiples() takes for a printer: the nozzles' own min_layer_height and max_layer_height
// (0 there means 0.75 x the nozzle diameter), the strictest across the nozzles; not raised to the objects' heights as the
// tower's cap is. {0, 0} without nozzles.
std::pair<double, double> nozzle_layer_height_limits(const ConfigBase &config);

// Shared tool pass, S1 (tests/spike_shared_tool_pass.md 2): layers of different objects less than the finest height apart
// print in one pass per filament and share its tool change. S1 only decides the groups (ToolOrdering); the export does
// not follow them yet (S2), so a sliced plate's G-code does not change.

// One printed Z of the plate-wide ordering, ascending.
struct MixedLayeringSharedLayer
{
    double           z          = 0.;
    std::vector<int> objects;           // the objects with an object or a support layer at z (a support layer counts as its object)
    bool             groupable  = true; // an object layer above the first layer; false: a support-only or raft Z, or the first layer
    double           span_below = 0.;   // T at z: a group this Z anchors spans less than this (the finest / local height); 0: no group
};

// The grouping rule (spike 2.2). Walk the Zs upwards; the lowest Z not in a group opens one and anchors it. The next Z
// joins while (1) it is less than the anchor's span_below above the anchor (within EPSILON), (2) none of its objects is
// in the group already, (3) it is groupable, (4) each of its objects may share with each member's (may_share(a, b),
// called with a != b only), and (the first layer is never groupable) (5); the first Z that fails closes the group. A
// group is a run of consecutive Zs. A Z that is not groupable is always alone.
// Returns, per Z, the index of the Z anchoring its group (itself when alone). Pure and deterministic.
std::vector<size_t> mixed_layering_shared_groups(const std::vector<MixedLayeringSharedLayer> &layers,
                                                 const std::function<bool(int, int)>          &may_share);

// The tool changes of a plate printed layer by layer, each layer starting with the filament loaded (when it prints it)
// and the others in ascending order: once per Z, and once per group of `anchors` (the union of its members' filaments).
// The model the "group only when it saves a tool change" rule decides with (owner D5, 2026-12-12); exact for two
// filaments, an estimate for more (the flush-volume reorder may pick another order).
struct MixedLayeringSharedCount
{
    size_t without = 0; // one pass per Z
    size_t with    = 0; // one pass per group
    bool   saves() const { return with < without; }
};
MixedLayeringSharedCount mixed_layering_shared_tool_changes(const std::vector<std::vector<unsigned int>> &layer_filaments,
                                                           const std::vector<size_t>                     &anchors);

// The clearance two objects need between their footprints to share passes (decision 3): max(2 mm, 3 x nozzle diameter).
double mixed_layering_shared_clearance(double nozzle_diameter);
// Whether every hull of `a` is at least `clearance` (mm) from every hull of `b` (convex hulls, scaled coordinates, one per
// object instance). A hull inside another's (a pin in a ring) or touching it is not clear.
bool mixed_layering_hulls_clear(const Polygons &a, const Polygons &b, double clearance);
// Decision 9: whether a printer may print shared passes. One nozzle (single-extruder multi-material counts as one), a
// Bambu Lab printer (its second nozzle lifts) or a tool changer; refused on other multi-nozzle printers (IDEX: the idle
// nozzle may stay at print height) until looked at.
bool mixed_layering_shared_printer_ok(size_t nozzles, bool bambu, bool tool_changer);

} // namespace Slic3r
