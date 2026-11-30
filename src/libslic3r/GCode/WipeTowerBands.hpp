// Edge: Type 2 prime tower material-category bands (tests/design_type2_tower_material_blocks.md, PR 1).
//
// A pure planner, kept apart from WipeTower2 so it can be unit-tested without G-code. Every adhesiveness
// category on the tower gets one band across the tower depth (full width). A band is as deep as the most its
// category takes on any layer, and keeps that depth (and its place) on every layer up to the tower's last tool
// change (D3, the "prism"), so the purges of one category always land on that category.

#ifndef slic3r_GCode_WipeTowerBands_hpp_
#define slic3r_GCode_WipeTowerBands_hpp_

#include <algorithm>
#include <cstddef>
#include <vector>

namespace Slic3r {
namespace WipeTowerBands {

// One planned tool change as the band planner sees it.
struct Change
{
    int   old_category = 0;
    int   new_category = 0;
    // The depth the change reserves today (ram + wipe, the wipe sharing the ram's last row).
    float required_depth = 0.f;
    // The old filament's ram rows (0 when it does not ram).
    float ramming_depth = 0.f;
    // The new filament's wipe planned on fresh rows (no shared first line), used when the change is split.
    float split_wipe_depth = 0.f;

    // A change between categories with a ram is split: the ram goes into the old filament's band and the wipe
    // into the new one's. Everything else keeps today's one box, in the new filament's band.
    bool split() const { return old_category != new_category && ramming_depth > 0.f; }
};

struct Layer
{
    std::vector<Change> changes;
};

// Where one change landed on its layer: cursors in the layer's own (writer-local, before the 180 degree turn)
// depth coordinates, the same coordinates WipeTower2 keeps in m_depth_traversed.
struct Placement
{
    float ram_cursor  = 0.f; // where the box (ram, or the whole box when not split) starts
    float wipe_cursor = 0.f; // where the wipe starts: ram_cursor when not split
};

struct LayerPlan
{
    std::vector<float>     local_start; // per band: where the band starts on this layer (after the mirror)
    std::vector<float>     used;        // per band: depth the layer's changes take in it
    std::vector<Placement> placements;  // per change of the layer, in order
    bool                   turned = false;
};

struct Plan
{
    std::vector<int>       categories; // band order: by first appearance in the plan
    std::vector<float>     start;      // per band: start in the unturned frame
    std::vector<float>     depth;      // per band
    float                  total = 0.f;
    std::vector<LayerPlan> layers;

    int band_of(int category) const
    {
        for (size_t i = 0; i < categories.size(); ++i)
            if (categories[i] == category)
                return int(i);
        return -1;
    }
    // The band's span in the unturned frame (what every layer reproduces after its mirror).
    float band_end(size_t band) const { return start[band] + depth[band]; }
};

// Distinct categories over all changes, in first-appearance order (old filament first, as Type 1 does).
inline std::vector<int> categories_of(const std::vector<Layer> &layers)
{
    std::vector<int> out;
    auto add = [&out](int c) {
        if (std::find(out.begin(), out.end(), c) == out.end())
            out.push_back(c);
    };
    for (const Layer &layer : layers)
        for (const Change &c : layer.changes) {
            add(c.old_category);
            add(c.new_category);
        }
    return out;
}

// turned(layer_idx): whether the layer is printed turned by 180 degrees about the tower centre. The writer
// maps a turned layer's local depth d to (total - d) in the cursor frame (it turns about the middle of the
// tower depth, which is total + one perimeter width deep, and the boxes start half a perimeter width in), so a
// band [s, s + depth] is laid at [total - s - depth, total - s] on such a layer.
//
// guard: extra depth at the end of every band (in the direction its changes stack), so a last purge row that runs
// a little past its box (the wipe loop may lay one row beyond the planned rows' centre) still stays in its band.
template<class TurnedFn> Plan plan(const std::vector<Layer> &layers, TurnedFn turned, float guard = 0.f)
{
    Plan p;
    p.categories = categories_of(layers);
    const size_t nb = p.categories.size();
    p.depth.assign(nb, 0.f);

    auto band_use = [&p, nb](const Layer &layer) {
        std::vector<float> use(nb, 0.f);
        for (const Change &c : layer.changes) {
            const int ob = p.band_of(c.old_category), nbi = p.band_of(c.new_category);
            if (c.split()) {
                use[size_t(ob)] += c.ramming_depth;
                use[size_t(nbi)] += c.split_wipe_depth;
            } else
                use[size_t(nbi)] += c.required_depth;
        }
        return use;
    };
    for (const Layer &layer : layers) {
        const std::vector<float> use = band_use(layer);
        for (size_t b = 0; b < nb; ++b)
            p.depth[b] = std::max(p.depth[b], use[b]);
    }
    for (size_t b = 0; b < nb; ++b)
        p.depth[b] += guard;
    p.start.assign(nb, 0.f);
    for (size_t b = 0; b < nb; ++b) {
        p.start[b] = p.total;
        p.total += p.depth[b];
    }

    p.layers.reserve(layers.size());
    for (size_t li = 0; li < layers.size(); ++li) {
        LayerPlan lp;
        lp.turned = turned(li);
        lp.local_start.resize(nb);
        for (size_t b = 0; b < nb; ++b)
            lp.local_start[b] = lp.turned ? p.total - p.start[b] - p.depth[b] : p.start[b];
        lp.used.assign(nb, 0.f);
        for (const Change &c : layers[li].changes) {
            const size_t ob = size_t(p.band_of(c.old_category)), nbi = size_t(p.band_of(c.new_category));
            Placement    pl;
            if (c.split()) {
                pl.ram_cursor = lp.local_start[ob] + lp.used[ob];
                lp.used[ob] += c.ramming_depth;
                pl.wipe_cursor = lp.local_start[nbi] + lp.used[nbi];
                lp.used[nbi] += c.split_wipe_depth;
            } else {
                pl.ram_cursor = pl.wipe_cursor = lp.local_start[nbi] + lp.used[nbi];
                lp.used[nbi] += c.required_depth;
            }
            lp.placements.push_back(pl);
        }
        p.layers.push_back(std::move(lp));
    }
    return p;
}

} // namespace WipeTowerBands
} // namespace Slic3r

#endif // slic3r_GCode_WipeTowerBands_hpp_
