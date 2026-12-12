#pragma once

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
// Both take their limits from mixed_layering_tower_params() and their answer from mixed_layering_tower_joins(). A smarter
// tower layer choice (the ladder search, a shared tool pass) replaces mixed_layering_tower_joins() and adds what it needs
// to MixedLayeringTowerParams / MixedLayeringTowerLayer; neither caller changes its rule.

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

    bool   on() const { return finest > 0.; }
    // T at z: a printing layer less than max(min_tower_height, this) above the tower layer below joins it (cap aside).
    double join_below(double z) const { return local.empty() ? finest : local.at(z); }
};

// The one params builder: floor and cap from the printer config (tower_min_layer_height() floored at 1 um,
// tower_max_layer_height()), T from the plate's finest object layer height, and the local T when objects print their
// own layers.
MixedLayeringTowerParams mixed_layering_tower_params(const ConfigBase &config, double finest, double coarsest,
                                                     MixedLayeringLocalHeight local = MixedLayeringLocalHeight());

// A layer that gets a tower layer (LayerTools::has_wipe_tower), in Z order.
struct MixedLayeringTowerLayer
{
    double z      = 0.;   // print_z
    bool   prints = true; // it prints something: only such a layer joins, and only such a layer bounds the cap
};

// For each layer, whether it joins the tower layer below (1) or starts its own (0). The first layer never joins.
// - Floor: a printing layer less than min_tower_height above the tower layer below always joins.
// - Threshold: a printing layer less than max(min_tower_height, join_below(z)) above it joins, unless
// - Cap: the next printing layer would then be more than max_layer_height above that tower layer. The floor wins over the
//   cap, so the worst overshoot is under min_tower_height.
// A gap is measured from the tower layer below (the Z the joined purges print at), within EPSILON.
// Pure and deterministic: fill_wipe_tower_partitions() runs several times per slice and must get one answer.
std::vector<char> mixed_layering_tower_joins(const std::vector<MixedLayeringTowerLayer> &layers, const MixedLayeringTowerParams &params);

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

} // namespace Slic3r
