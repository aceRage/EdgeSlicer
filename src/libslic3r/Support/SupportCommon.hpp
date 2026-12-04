#ifndef slic3r_SupportCommon_hpp_
#define slic3r_SupportCommon_hpp_

#include "../Layer.hpp"
#include "../Polygon.hpp"
#include "../Print.hpp"
#include "SupportLayer.hpp"
#include "SupportParameters.hpp"

namespace Slic3r {

class PrintObject;
class SupportLayer;

// Turn some of the base layers into base interface layers.
// For soluble interfaces with non-soluble bases, print maximum two first interface layers with the base
// extruder to improve adhesion of the soluble filament to the base.
// For Organic supports, merge top_interface_layers & top_base_interface_layers with the interfaces
// produced by this function.
std::pair<SupportGeneratorLayersPtr, SupportGeneratorLayersPtr> generate_interface_layers(
    const PrintObjectConfig           &config,
    const SupportParameters           &support_params,
    const SupportGeneratorLayersPtr   &bottom_contacts,
    const SupportGeneratorLayersPtr   &top_contacts,
    // Input / output, will be merged with output
    SupportGeneratorLayersPtr         &top_interface_layers,
    SupportGeneratorLayersPtr         &top_base_interface_layers,
    // Input, will be trimmed with the newly created interface layers.
    SupportGeneratorLayersPtr         &intermediate_layers,
    SupportGeneratorLayerStorage      &layer_storage);

// Generate raft layers, also expand the 1st support layer
// in case there is no raft layer to improve support adhesion.
SupportGeneratorLayersPtr generate_raft_base(
	const PrintObject				&object,
	const SupportParameters			&support_params,
	const SlicingParameters			&slicing_params,
	const SupportGeneratorLayersPtr &top_contacts,
	const SupportGeneratorLayersPtr &interface_layers,
	const SupportGeneratorLayersPtr &base_interface_layers,
	const SupportGeneratorLayersPtr &base_layers,
	SupportGeneratorLayerStorage    &layer_storage);

void tree_supports_generate_paths(ExtrusionEntitiesPtr &dst, const Polygons &polygons, const Flow &flow, const SupportParameters &support_params);

void fill_expolygons_with_sheath_generate_paths(
    ExtrusionEntitiesPtr &dst, const Polygons &polygons, Fill *filler, float density, ExtrusionRole role, const Flow &flow, const SupportParameters& support_params, bool with_sheath, bool no_sort);

// returns sorted layers
SupportGeneratorLayersPtr generate_support_layers(
	PrintObject							&object,
    const SupportGeneratorLayersPtr     &raft_layers,
    const SupportGeneratorLayersPtr     &bottom_contacts,
    const SupportGeneratorLayersPtr     &top_contacts,
    const SupportGeneratorLayersPtr     &intermediate_layers,
    const SupportGeneratorLayersPtr     &interface_layers,
    const SupportGeneratorLayersPtr     &base_interface_layers);

// Ultra (support groups, plan 2026-09-02 Stage 3 3.6): per-group interface parameters plus the
// per-object-layer claim that decides which piece of a SHARED contact layer belongs to the group.
// Passing nullptr for `groups` - the default - is exactly today's single-config behaviour, so
// every call site that does not pass one is unchanged.
struct SupportGroupToolpaths {
    // The group's resolved PrintObjectConfig: the object's, with this group's part-level support
    // overrides applied (PrintObject::support_groups()).
    const PrintObjectConfig     *config { nullptr };
    // SupportParameters built from that config.
    const SupportParameters     *params { nullptr };
    // Per OBJECT layer. For groups >= 1 this is the group's footprint, expanded by the interface
    // margin and cut against every lower group, and a shared polygon is INTERSECTED with it. For
    // group 0 it is the union of all the others, and a shared polygon is what is LEFT after
    // subtracting it - so the K pieces partition the polygon exactly, with no overlap and no gap.
    const std::vector<Polygons> *claim  { nullptr };
    // 1-based support interface filament slot; 0 = "same as the object". When it is non-zero and
    // differs from the object's, this group's interface goes into SupportLayer::interface_by_extruder
    // rather than support_fills, which is what schedules the tool change (ToolOrdering.cpp).
    int                          interface_filament { 0 };
};

// Ultra (support groups): the object layer a SHARED contact layer sits against. The contact
// generators do set idx_object_layer_above / _below, but merge_contact_layers keeps only the
// surviving layer's index, and the organic tree's roof layers never had one, so fall back to
// support_group_object_layer_index_at() in the direction `use_above` names. Returns size_t(-1)
// only when there are no object layers at all.
size_t support_group_object_layer_index(const SupportGeneratorLayer &layer, bool use_above,
                                        const std::vector<coordf_t> &object_layer_zs);

// Ultra (support groups): cut one polygon set down to the piece group `g` owns. Groups >= 1 take
// the intersection with their own claim; group 0 takes the remainder - everything the others did
// not claim - so the K pieces partition `src` exactly, with no overlap and no gap. A missing claim
// gives group 0 everything, which is the conservative direction: geometry is never dropped.
Polygons support_group_piece(const Polygons &src, const std::vector<Polygons> *claim,
                             size_t idx_object_layer, size_t g);

// Ultra (support groups, Stage 4): the object layer a support surface at `z` belongs to. `above`
// picks the direction: a TOP contact or a roof sits BELOW the object layer it supports, so it wants
// the first object layer at or above z; a BOTTOM contact or a support floor rests ON the object, so
// it wants the last one at or below. The direction is not cosmetic - a part floating above the bed
// has an EMPTY footprint at the layers its own roof is printed at, so rounding the wrong way hands
// that roof to the default group and the group silently stops acting. The classic tree generator
// owns no SupportGeneratorLayer at all - its roof lives on SupportLayer::roof_areas - so it needs
// this on its own.
size_t support_group_object_layer_index_at(coordf_t z, const std::vector<coordf_t> &object_layer_zs, bool above);

// Ultra (support groups): the object's layer print_z values, the index space every claim is in.
std::vector<coordf_t> object_layer_print_zs(const PrintObject &object);

// Ultra (support groups, plan Stage 3 3.5): the config the SHARED SupportParameters is built from -
// the object's own, with the interface layer counts raised to the max over all groups. See the
// implementation for why the max, and note that it equals the object's own config whenever there is
// a single group, which is what keeps the off-mode output where it is.
// Stage 4 moved this here verbatim from SupportMaterial.cpp: the organic-tree generator needs the
// same three helpers, and one copy is the only way they can stay the same.
PrintObjectConfig support_shared_config(const PrintObject &object,
                                        const std::vector<PrintObject::SupportGroup> &groups);

// Ultra (support groups, plan Stage 3 3.5 / R3.1): fill the groups' masks and turn them into
// DISJOINT per-object-layer claims. Returns an EMPTY vector when there is a single group - the
// off-mode path then pays nothing at all, not one extra mesh slice and not one boolean.
// `shared_params` supplies the reach: how far a contact layer may sit outside the outline of the
// part it supports. See the implementation for the measured numbers behind it.
std::vector<std::vector<Polygons>> support_group_claims(const PrintObject &object,
                                                        std::vector<PrintObject::SupportGroup> &groups,
                                                        const SupportParameters &shared_params);

// Modifier support groups: how many object layers below a surface a tree's roof can be printed
// at. support_group_claims() projects every mask down that far for tree supports.
size_t support_group_tree_projection_depth(const PrintObject &object, const SupportParameters &shared_params);

// Modifier support groups: true when support_group_claims() recorded modifier claims, i.e. the
// object has a labelled modifier and more than one support group.
bool support_groups_have_modifier_claims(const std::vector<PrintObject::SupportGroup> &groups);

// Modifier support groups, PR 5 (per-area top Z distance): true for a group that asks for 0 mm on an
// object whose own gap is above 0. PrintObject::support_groups() only lets a modifier group keep a
// 0 mm gap where it can be honoured (PrintObject::support_group_honours_zero_gap()).
bool support_group_is_zero_gap(const PrintObject &object, const PrintObject::SupportGroup &group);
// The number of object layers the object's top Z distance spans, i.e. how many interface slabs
// support_group_fill_zero_gap() adds above a contact (at least 1).
size_t support_group_zero_gap_layers(const PrintObject &object);
// The SupportParameters of one support group. A 0 mm group asks the interface stage for that many
// fewer layers below the shared contact, so contact + interface + slabs stay at its configured count
// (never fewer than the contact itself), and its ironing moves to the topmost slab.
SupportParameters support_group_parameters(const PrintObject &object, const PrintObject::SupportGroup &group);
// The interface slabs that fill the object's gap in every 0 mm group's area: for each source layer
// (top contacts, interface layers) holding a piece the group claims for the surface it supports, the
// part of it under that surface, on every object layer between the source and the surface, minus
// the model at that layer grown by gap_xy. TopInterface layers tagged with the group; the one
// directly under the surface is marked zero_gap_top. Empty when no group is a 0 mm group.
SupportGeneratorLayersPtr support_group_fill_zero_gap(
    const PrintObject                               &object,
    const std::vector<PrintObject::SupportGroup>    &groups,
    const std::vector<std::vector<Polygons>>        &claims,
    const std::vector<coordf_t>                     &object_layer_zs,
    std::initializer_list<const SupportGeneratorLayersPtr*> sources,
    coordf_t                                         gap_xy,
    SupportGeneratorLayerStorage                    &layer_storage);

// One support surface a generator splits between the groups: the polygons and the object layer
// its claims are read at. `top` is a roof / top contact (it supports the layer above it).
struct SupportGroupSurface
{
    size_t   idx_object_layer;
    Polygons polygons;
    bool     top;
};

// Modifier support groups, D5 (design 3.3): the sliver rule. Moves modifier pieces too narrow
// for two interface lines back to their neighbour, and island scraps that narrow next to a
// modifier piece to the modifier, by editing `claims` (and the groups' modifier_claims) once, so
// every later split of the same surface agrees. Returns the labelled modifiers that kept some
// interface, in ModelObject::volumes order. A no-op returning nothing when there is no modifier
// claim - every object without a labelled modifier - so part-group output cannot move.
std::vector<const ModelVolume*> support_group_resolve_slivers(const PrintObject                      &object,
                                                              std::vector<PrintObject::SupportGroup> &groups,
                                                              std::vector<std::vector<Polygons>>     &claims,
                                                              const SupportParameters                &shared_params,
                                                              std::vector<SupportGroupSurface>        surfaces);

// Ultra (support groups, plan Stage 3 3.5): a sibling of every layer in `contacts` holding only the
// part of it group `g` owns. The clones are input to generate_interface_layers and are NEVER added
// to the layer graph, so generate_support_layers' assert(num_top_contacts <= 1) is untouched.
SupportGeneratorLayersPtr clone_contacts_masked(
    const SupportGeneratorLayersPtr &contacts,
    size_t                           g,
    const std::vector<Polygons>     &claim,
    const std::vector<coordf_t>     &object_layer_zs,
    SupportGeneratorLayerStorage    &layer_storage,
    bool                             use_above);

// Produce the support G-code.
// Used by both classic and tree supports.
void generate_support_toolpaths(
	SupportLayerPtrs    				&support_layers,
	const PrintObjectConfig 			&config,
	const SupportParameters 			&support_params,
	const SlicingParameters 			&slicing_params,
    const SupportGeneratorLayersPtr 	&raft_layers,
    const SupportGeneratorLayersPtr   	&bottom_contacts,
    const SupportGeneratorLayersPtr   	&top_contacts,
    const SupportGeneratorLayersPtr   	&intermediate_layers,
	const SupportGeneratorLayersPtr   	&interface_layers,
    const SupportGeneratorLayersPtr   	&base_interface_layers,
    // Ultra (support groups): nullptr / empty / a single entry all mean "one config", i.e. exactly
    // the code this function has always run.
    const std::vector<SupportGroupToolpaths> *groups = nullptr,
    const std::vector<coordf_t>              *object_layer_zs = nullptr);

// FN_HIGHER_EQUAL: the provided object pointer has a Z value >= of an internal threshold.
// Find the first item with Z value >= of an internal threshold of fn_higher_equal.
// If no vec item with Z value >= of an internal threshold of fn_higher_equal is found, return vec.size()
// If the initial idx is size_t(-1), then use binary search.
// Otherwise search linearly upwards.
template<typename IteratorType, typename IndexType, typename FN_HIGHER_EQUAL>
IndexType idx_higher_or_equal(IteratorType begin, IteratorType end, IndexType idx, FN_HIGHER_EQUAL fn_higher_equal)
{
    auto size = int(end - begin);
    if (size == 0) {
        idx = 0;
    } else if (idx == IndexType(-1)) {
        // First of the batch of layers per thread pool invocation. Use binary search.
        int idx_low  = 0;
        int idx_high = std::max(0, size - 1);
        while (idx_low + 1 < idx_high) {
            int idx_mid  = (idx_low + idx_high) / 2;
            if (fn_higher_equal(begin[idx_mid]))
                idx_high = idx_mid;
            else
                idx_low  = idx_mid;
        }
        idx =  fn_higher_equal(begin[idx_low])  ? idx_low  :
              (fn_higher_equal(begin[idx_high]) ? idx_high : size);
    } else {
        // For the other layers of this batch of layers, search incrementally, which is cheaper than the binary search.
        while (int(idx) < size && ! fn_higher_equal(begin[idx]))
            ++ idx;
    }
    return idx;
}
template<typename T, typename IndexType, typename FN_HIGHER_EQUAL>
IndexType idx_higher_or_equal(const std::vector<T>& vec, IndexType idx, FN_HIGHER_EQUAL fn_higher_equal)
{
    return idx_higher_or_equal(vec.begin(), vec.end(), idx, fn_higher_equal);
}

// FN_LOWER_EQUAL: the provided object pointer has a Z value <= of an internal threshold.
// Find the first item with Z value <= of an internal threshold of fn_lower_equal.
// If no vec item with Z value <= of an internal threshold of fn_lower_equal is found, return -1.
// If the initial idx is < -1, then use binary search.
// Otherwise search linearly downwards.
template<typename IT, typename FN_LOWER_EQUAL>
int idx_lower_or_equal(IT begin, IT end, int idx, FN_LOWER_EQUAL fn_lower_equal)
{
    auto size = int(end - begin);
    if (size == 0) {
        idx = -1;
    } else if (idx < -1) {
        // First of the batch of layers per thread pool invocation. Use binary search.
        int idx_low  = 0;
        int idx_high = std::max(0, size - 1);
        while (idx_low + 1 < idx_high) {
            int idx_mid  = (idx_low + idx_high) / 2;
            if (fn_lower_equal(begin[idx_mid]))
                idx_low  = idx_mid;
            else
                idx_high = idx_mid;
        }
        idx =  fn_lower_equal(begin[idx_high]) ? idx_high :
              (fn_lower_equal(begin[idx_low ]) ? idx_low  : -1);
    } else {
        // For the other layers of this batch of layers, search incrementally, which is cheaper than the binary search.
        while (idx >= 0 && ! fn_lower_equal(begin[idx]))
            -- idx;
    }
    return idx;
}
template<typename T, typename FN_LOWER_EQUAL>
int idx_lower_or_equal(const std::vector<T*> &vec, int idx, FN_LOWER_EQUAL fn_lower_equal)
{
    return idx_lower_or_equal(vec.begin(), vec.end(), idx, fn_lower_equal);
}

} // namespace Slic3r

#endif /* slic3r_SupportCommon_hpp_ */
