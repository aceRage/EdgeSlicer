// Edge: Type 2 prime tower material-category bands (tests/design_type2_tower_material_blocks.md, PR 1).
//
// A pure planner, kept apart from WipeTower2 so it can be unit-tested without G-code. Every adhesiveness
// category on the tower gets one band across the tower depth (full width). A band is as deep as the most its
// category takes on any layer, and keeps that depth (and its place) on every layer up to the tower's last tool
// change (D3, the "prism"), so the purges of one category always land on that category.
//
// Shrinking bands (D3 follow-up, design section 10): with `shrink`, the bands are ordered by their category's last use
// (the longest-used band first, ties by first appearance), and a band is laid only up to that last use. The live bands
// of a layer are then always a prefix of the band order, every live band keeps its place, and each layer's footprint lies
// inside the one below. When every category is used up to the last layer nothing shrinks and the plan is the prism.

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
    // A planner layer that only sizes its bands (the end-of-print unload, laid in the last layer's frame): it does not
    // count as a use for the band order or for shrinking.
    bool sizing_only = false;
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
    std::vector<bool>      live;        // per band: laid on this layer (always true without shrinking)
    // The layer's depth: the sum of its live bands' depths. The layer is laid as a prism of this depth, turned about its
    // own middle, and placed in the tower by `shift` (0 unturned, total - depth turned), so each live band keeps the
    // span [start, start + depth] it has on every layer. Without shrinking: total and 0.
    float                  depth  = 0.f;
    float                  shift  = 0.f;
    bool                   turned = false;
};

struct Plan
{
    std::vector<int>       categories; // band order: by first appearance; with shrinking by last use, then first appearance
    std::vector<float>     start;      // per band: start in the unturned frame
    std::vector<float>     depth;      // per band
    std::vector<size_t>    last_use;   // per band: the last (not sizing-only) layer with the category as old or new filament
    // per band: the last layer that lays it. Its last use, or the last layer when the band starts below the plan's floor
    // (min_depth: a band under the floor stays laid, filled like the prism's unused bands). Without shrinking: the last layer.
    std::vector<size_t>    last_laid;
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
// band [s, s + depth] is laid at [total - s - depth, total - s] on such a layer. With shrinking, a layer of depth T is
// laid as its own prism (the band at [T - s - depth, T - s]) and the caller shifts it by total - T.
//
// guard: extra depth at the end of every band (in the direction its changes stack), so a last purge row that runs
// a little past its box (the wipe loop may lay one row beyond the planned rows' centre) still stays in its band.
//
// min_depth (with shrinking): no layer is laid shallower than this. Bands starting below it are laid up to the last layer
// even after their last use (the rib wall's floor, WipeTower2::plan_material_blocks()).
template<class TurnedFn>
Plan plan(const std::vector<Layer> &layers, TurnedFn turned, float guard = 0.f, bool shrink = false, float min_depth = 0.f)
{
    Plan p;
    p.categories = categories_of(layers);
    const size_t nb = p.categories.size();

    // Last use per category (first-appearance index), over the layers that lay something.
    {
        std::vector<size_t> last(nb, 0);
        for (size_t li = 0; li < layers.size(); ++li) {
            if (layers[li].sizing_only)
                continue;
            for (const Change &c : layers[li].changes)
                for (int cat : { c.old_category, c.new_category })
                    last[size_t(p.band_of(cat))] = li;
        }
        if (shrink) {
            // The longest-used band first, so the bands drop out from the back; stable, so ties keep first appearance
            // (every category used on the last layer: the order, and so the tower, of the prism).
            std::vector<size_t> order(nb);
            for (size_t b = 0; b < nb; ++b)
                order[b] = b;
            std::stable_sort(order.begin(), order.end(), [&last](size_t a, size_t b) { return last[a] > last[b]; });
            std::vector<int>    categories(nb);
            std::vector<size_t> last_sorted(nb);
            for (size_t b = 0; b < nb; ++b) {
                categories[b]  = p.categories[order[b]];
                last_sorted[b] = last[order[b]];
            }
            p.categories = std::move(categories);
            last         = std::move(last_sorted);
        }
        p.last_use = std::move(last);
    }
    // A band is laid on a layer at or below its last laid layer; everywhere without shrinking, and on a sizing-only layer.
    auto live_on = [&p, shrink, &layers](size_t band, size_t li) {
        return !shrink || layers[li].sizing_only || li <= p.last_laid[band];
    };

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
    // The last layer that lays something (a sizing-only layer is laid in its frame).
    size_t last_layer = 0;
    for (size_t li = 0; li < layers.size(); ++li)
        if (!layers[li].sizing_only)
            last_layer = li;
    p.last_laid.assign(nb, last_layer);
    if (shrink)
        for (size_t b = 0; b < nb; ++b)
            if (!(p.start[b] < min_depth))
                p.last_laid[b] = p.last_use[b];

    p.layers.reserve(layers.size());
    for (size_t li = 0; li < layers.size(); ++li) {
        LayerPlan lp;
        lp.turned = turned(li);
        lp.live.resize(nb);
        lp.depth = 0.f;
        for (size_t b = 0; b < nb; ++b) {
            lp.live[b] = live_on(b, li);
            if (lp.live[b])
                lp.depth += p.depth[b];
        }
        // Without shrinking every band is live: the depth is the total, summed in the same order (bit for bit).
        if (!shrink)
            lp.depth = p.total;
        lp.shift = lp.turned ? p.total - lp.depth : 0.f;
        lp.local_start.resize(nb);
        for (size_t b = 0; b < nb; ++b)
            lp.local_start[b] = lp.turned ? lp.depth - p.start[b] - p.depth[b] : p.start[b];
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
