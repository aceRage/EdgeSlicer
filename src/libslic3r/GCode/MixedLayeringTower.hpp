#pragma once

#include <utility>
#include <vector>

namespace Slic3r {

// Mixed layer heights with a prime tower (tests/design_mixed_layer_heights_tower.md 3.1, PR 1 and PR 3): which layers of
// a plate tower over objects of different layering start a tower layer of their own and which join the tower layer below
// (their tool changes then purge there, at that layer's Z and height).
//
// One implementation for both users, so they cannot drift apart:
// - ToolOrdering::fill_wipe_tower_partitions() on the sliced layers of a plate Print::wipe_tower_mixed_layering() accepted;
// - the pre-slice replay of WipeTowerEstimate.cpp (mixed_layering_purge_factor()) on the layers the objects will print.
// A smarter tower layer choice starts at mixed_layering_tower_joins(); the floor and cap and the per-layer threshold are
// still derived by each user (a later shared-parameters step).

// Whether a plate's objects differ in layering: the one test of Print (wipe_tower_mixed_layering(), the tower checks) and
// of the pre-slice estimate (mixed_layering_heights_differ()), so both always agree on which plates are mixed.
// - layer_heights: each object's layer_height. Two differ by more than EPSILON (PR 1, the old refusal), or
// - profiles: each object's layer height profile (PrintObject::update_layer_height_profile()), given for every object
//   when one of them has a variable layer height profile or height range modifiers, else empty (PR 3). They differ when
//   an object's profile differs from the tallest object's, element by element over the shorter of the two (within
//   0.5 * EPSILON): the comparison of the old "same variable layer height" refusal, so a short object whose profile is a
//   prefix of a tall one's is the same.
bool mixed_layering_differs(const std::vector<double> &layer_heights, const std::vector<std::vector<double>> &profiles);

// A layer that gets a tower layer (LayerTools::has_wipe_tower), in Z order.
struct MixedLayeringTowerLayer
{
    double z          = 0.;   // print_z
    bool   prints     = true; // it prints something: only such a layer joins, and only such a layer bounds the cap
    double join_below = 0.;   // T at this Z: a gap to the tower layer below under it joins (0: the floor only)
};

// For each layer, whether it joins the tower layer below (1) or starts its own (0). The first layer never joins.
// - Floor: a printing layer less than min_tower_height above the tower layer below always joins.
// - Threshold: a printing layer less than max(min_tower_height, join_below) above it joins, unless
// - Cap: the next printing layer would then be more than max_layer_height above that tower layer. The floor wins over the
//   cap, so the worst overshoot is under min_tower_height.
// A gap is measured from the tower layer below (the Z the joined purges print at), within EPSILON.
std::vector<char> mixed_layering_tower_joins(const std::vector<MixedLayeringTowerLayer> &layers, double min_tower_height,
                                             double max_layer_height);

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

} // namespace Slic3r
