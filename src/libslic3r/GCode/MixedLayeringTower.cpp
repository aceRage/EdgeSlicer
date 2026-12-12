#include "MixedLayeringTower.hpp"

#include "../ClipperUtils.hpp"
#include "../Config.hpp"
#include "../libslic3r.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>

namespace Slic3r {

bool mixed_layering_differs(const std::vector<double> &layer_heights, const std::vector<std::vector<double>> &profiles)
{
    if (layer_heights.size() >= 2) {
        const double first = layer_heights.front();
        if (std::any_of(layer_heights.begin() + 1, layer_heights.end(), [first](double h) { return std::abs(h - first) > EPSILON; }))
            return true;
    }
    if (profiles.size() < 2)
        return false;
    // A profile is (z, height) pairs; its last z is the object's top.
    auto top = [](const std::vector<double> &profile) { return profile.size() >= 2 ? profile[profile.size() - 2] : 0.; };
    size_t tallest = 0;
    for (size_t i = 1; i < profiles.size(); ++i)
        if (top(profiles[i]) > top(profiles[tallest]))
            tallest = i;
    // Layers closer than EPSILON are merged later: a bit more sensitive, so two different layers are never taken as one.
    const double eps = 0.5 * EPSILON;
    for (size_t i = 0; i < profiles.size(); ++i) {
        if (i == tallest)
            continue;
        for (size_t k = 0; k < profiles[i].size() && k < profiles[tallest].size(); ++k)
            if (std::abs(profiles[i][k] - profiles[tallest][k]) > eps)
                return true;
    }
    return false;
}

namespace {

// A config's option, or its definition's default when the config does not hold it (a partial DynamicPrintConfig).
const ConfigOptionFloats *floats_of(const ConfigBase &config, const char *key)
{
    const ConfigOption *opt = config.option(key);
    if (opt == nullptr)
        if (const ConfigDef *def = config.def(); def != nullptr)
            if (const ConfigOptionDef *opt_def = def->get(key); opt_def != nullptr)
                opt = opt_def->default_value.get();
    return dynamic_cast<const ConfigOptionFloats *>(opt);
}

const std::vector<double> &nozzle_diameters(const ConfigBase &config)
{
    static const std::vector<double> none;
    const ConfigOptionFloats        *nozzles = floats_of(config, "nozzle_diameter");
    return nozzles != nullptr ? nozzles->values : none;
}

// A nozzle's max_layer_height; 0 there means 0.75 x the nozzle diameter.
double nozzle_max_layer_height(const ConfigOptionFloats *max_opt, const std::vector<double> &nozzles, size_t i)
{
    double mlh = max_opt != nullptr && !max_opt->values.empty() ? max_opt->get_at(i) : 0.;
    if (mlh == 0.)
        mlh = 0.75 * nozzles[i];
    return mlh;
}

double nozzle_min_layer_height(const ConfigOptionFloats *min_opt, size_t i)
{
    return min_opt != nullptr && !min_opt->values.empty() ? min_opt->get_at(i) : 0.07;
}

} // namespace

double tower_min_layer_height(const ConfigBase &config)
{
    const std::vector<double> &nozzles = nozzle_diameters(config);
    if (nozzles.empty())
        return 0.;
    const ConfigOptionFloats *min_opt          = floats_of(config, "min_layer_height");
    double                    min_layer_height = std::numeric_limits<double>::max();
    for (size_t i = 0; i < nozzles.size(); ++i)
        min_layer_height = std::min(min_layer_height, nozzle_min_layer_height(min_opt, i));
    return min_layer_height;
}

double tower_max_layer_height(const ConfigBase &config, double coarsest_layer_height)
{
    const std::vector<double> &nozzles          = nozzle_diameters(config);
    const ConfigOptionFloats  *max_opt          = floats_of(config, "max_layer_height");
    double                     max_layer_height = std::numeric_limits<double>::max();
    for (size_t i = 0; i < nozzles.size(); ++i)
        max_layer_height = std::min(max_layer_height, nozzle_max_layer_height(max_opt, nozzles, i));
    // The Prusa3D Fast (0.35mm layer height) print profile sets a higher layer height than what is normally allowed
    // by the nozzle. This is a hack and it works by increasing extrusion width. See GH #3919.
    return std::max(max_layer_height, coarsest_layer_height);
}

MixedLayeringTowerParams mixed_layering_tower_params(const ConfigBase &config, double finest, double coarsest, MixedLayeringLocalHeight local)
{
    MixedLayeringTowerParams params;
    params.min_tower_height = std::max(tower_min_layer_height(config), 1e-3);
    params.max_layer_height = tower_max_layer_height(config, coarsest);
    params.finest           = finest;
    params.local            = std::move(local);
    return params;
}

MixedLayeringTowerLadder mixed_layering_tower_ladder(const std::vector<MixedLayeringTowerLayer> &layers, const MixedLayeringTowerParams &params)
{
    const double             min_tower_height = params.min_tower_height;
    const double             max_layer_height = params.max_layer_height;
    MixedLayeringTowerLadder ladder;
    ladder.joins.assign(layers.size(), 0);
    ladder.tower_z.assign(layers.size(), 0.);
    ladder.tower_height.assign(layers.size(), 0.);
    double tower_z      = 0.;
    double tower_height = 0.;
    bool   has_tower    = false;
    for (size_t i = 0; i < layers.size(); ++i) {
        const MixedLayeringTowerLayer &layer = layers[i];
        bool                           join  = false;
        if (has_tower && layer.prints) {
            const double gap = layer.z - tower_z;
            join             = gap + EPSILON < std::max(min_tower_height, params.join_below(layer.z));
            if (join && !(gap + EPSILON < min_tower_height)) {
                // The cap: the next layer that could start a tower layer, measured from the tower layer this one would join.
                for (size_t j = i + 1; j < layers.size(); ++j)
                    if (layers[j].prints) {
                        if (layers[j].z - tower_z > max_layer_height + EPSILON)
                            join = false;
                        break;
                    }
            }
        }
        if (join) {
            ladder.joins[i] = 1;
            ladder.joined_changes += layer.changes;
        } else {
            // The same arithmetic as ToolOrdering's wipe_tower_layer_height: this Z less the tower layer below's.
            tower_height = layer.z - tower_z;
            tower_z      = layer.z;
            has_tower    = true;
        }
        ladder.tower_z[i]      = tower_z;
        ladder.tower_height[i] = tower_height;
    }
    return ladder;
}

std::vector<char> mixed_layering_tower_joins(const std::vector<MixedLayeringTowerLayer> &layers, const MixedLayeringTowerParams &params)
{
    return mixed_layering_tower_ladder(layers, params).joins;
}

double mixed_layering_depth_measure(const std::vector<MixedLayeringTowerLayer> &layers, const MixedLayeringTowerLadder &ladder,
                                    const MixedLayeringTowerParams &params)
{
    assert(ladder.joins.size() == layers.size());
    const size_t n      = params.filaments;
    auto         volume = [&](const MixedLayeringToolChange &change) {
        return n > 0 && params.purge_volume.size() == n * n && change.from < n && change.to < n ? params.purge_volume[change.from * n + change.to] : 1.;
    };
    auto block = [&](const MixedLayeringToolChange &change) {
        return change.to < params.category.size() ? size_t(std::max(0, params.category[change.to])) : size_t(0);
    };
    std::vector<double> worst; // per block: the worst tower layer's volume per mm
    std::vector<double> load;  // per block: the current tower layer's volume
    double              height = 0.;
    auto                finish = [&]() {
        if (height > EPSILON)
            for (size_t c = 0; c < load.size(); ++c)
                if (load[c] > 0.) {
                    if (worst.size() <= c)
                        worst.resize(c + 1, 0.);
                    worst[c] = std::max(worst[c], load[c] / height);
                }
        std::fill(load.begin(), load.end(), 0.);
    };
    auto add = [&](size_t c, double v) {
        if (load.size() <= c)
            load.resize(c + 1, 0.);
        load[c] += v;
    };
    for (size_t i = 0; i < layers.size() && i < ladder.joins.size(); ++i) {
        if (!ladder.joins[i]) {
            if (i > 0)
                finish();
            height = ladder.tower_height[i];
        }
        const MixedLayeringTowerLayer &layer = layers[i];
        if (layer.tool_changes.empty())
            add(0, double(layer.changes));
        else
            for (const MixedLayeringToolChange &change : layer.tool_changes)
                add(block(change), volume(change));
    }
    if (!layers.empty())
        finish();
    double measure = 0.;
    for (double w : worst)
        measure += w;
    return measure;
}

void MixedLayeringLocalHeight::add_object(double bottom, std::vector<double> print_zs)
{
    if (!print_zs.empty())
        m_objects.emplace_back(bottom, std::move(print_zs));
}

double MixedLayeringLocalHeight::at(double z) const
{
    double thinnest = 0.;
    for (const auto &[bottom, zs] : m_objects) {
        if (z <= bottom + EPSILON || z > zs.back() + EPSILON)
            continue;
        // The layer whose top is the first at or above z.
        const auto   it     = std::lower_bound(zs.begin(), zs.end(), z - EPSILON);
        const double below  = it == zs.begin() ? bottom : *(it - 1);
        const double height = *it - below;
        if (height > EPSILON && (thinnest == 0. || height < thinnest))
            thinnest = height;
    }
    return thinnest;
}

std::vector<std::pair<double, double>> mixed_layering_whole_multiples(std::vector<double> heights, double min_layer_height,
                                                                      double max_layer_height)
{
    std::vector<std::pair<double, double>> out;
    heights.erase(std::remove_if(heights.begin(), heights.end(), [](double h) { return !(h > EPSILON); }), heights.end());
    if (heights.size() < 2)
        return out;
    std::sort(heights.begin(), heights.end());
    heights.erase(std::unique(heights.begin(), heights.end(), [](double a, double b) { return std::abs(a - b) < EPSILON; }), heights.end());
    const double finest = heights.front();
    for (size_t i = 1; i < heights.size(); ++i) {
        const double height = heights[i];
        const double k      = std::round(height / finest);
        if (k >= 1. && std::abs(height - k * finest) < EPSILON)
            continue; // already shares every change
        // The two multiples around it; the nearest within the limits, a tie to the thicker.
        const double lower = std::max(1., std::floor(height / finest)) * finest;
        const double upper = lower + finest;
        auto         fits  = [&](double h) { return h + EPSILON >= min_layer_height && h <= max_layer_height + EPSILON; };
        double       best  = 0.;
        if (fits(upper) && (!fits(lower) || upper - height <= height - lower + EPSILON))
            best = upper;
        else if (fits(lower))
            best = lower;
        else {
            // Neither neighbour fits (a cap under the lower one): the thickest multiple under the cap, if any.
            for (double m = lower - finest; m > EPSILON; m -= finest)
                if (fits(m)) {
                    best = m;
                    break;
                }
        }
        if (best <= 0.)
            return {};
        // Rounded to 1 um, so 3 x 0.08 reads 0.24.
        out.emplace_back(height, std::round(best * 1000.) / 1000.);
    }
    return out;
}

std::pair<double, double> nozzle_layer_height_limits(const ConfigBase &config)
{
    const std::vector<double> &nozzles = nozzle_diameters(config);
    if (nozzles.empty())
        return {0., 0.};
    const ConfigOptionFloats *min_opt = floats_of(config, "min_layer_height");
    const ConfigOptionFloats *max_opt = floats_of(config, "max_layer_height");
    double                    lo = 0., hi = std::numeric_limits<double>::max();
    for (size_t i = 0; i < nozzles.size(); ++i) {
        lo = std::max(lo, nozzle_min_layer_height(min_opt, i));
        hi = std::min(hi, nozzle_max_layer_height(max_opt, nozzles, i));
    }
    return {lo, hi};
}

std::vector<size_t> mixed_layering_shared_groups(const std::vector<MixedLayeringSharedLayer> &layers,
                                                 const std::function<bool(int, int)>          &may_share)
{
    std::vector<size_t> anchors(layers.size());
    for (size_t i = 0; i < layers.size();) {
        anchors[i]                             = i;
        const MixedLayeringSharedLayer &anchor = layers[i];
        size_t                          j      = i + 1;
        if (anchor.groupable && anchor.span_below > EPSILON) {
            std::vector<int> members = anchor.objects;
            for (; j < layers.size(); ++j) {
                const MixedLayeringSharedLayer &layer = layers[j];
                if (! layer.groupable || ! (layer.z - anchor.z + EPSILON < anchor.span_below))
                    break;
                bool ok = true;
                for (const int object : layer.objects) {
                    for (const int member : members)
                        if (object == member || ! may_share(object, member)) {
                            ok = false;
                            break;
                        }
                    if (! ok)
                        break;
                }
                if (! ok)
                    break;
                members.insert(members.end(), layer.objects.begin(), layer.objects.end());
                anchors[j] = i;
            }
        }
        i = j;
    }
    return anchors;
}

namespace {

// Tool changes of one pass over `filaments` (sorted, unique) from `loaded`, starting with the loaded one when it is
// among them; updates `loaded`.
size_t pass_tool_changes(std::vector<unsigned int> filaments, unsigned int &loaded, bool &has_loaded)
{
    std::sort(filaments.begin(), filaments.end());
    filaments.erase(std::unique(filaments.begin(), filaments.end()), filaments.end());
    if (filaments.empty())
        return 0;
    if (has_loaded)
        if (auto it = std::find(filaments.begin(), filaments.end(), loaded); it != filaments.end())
            std::rotate(filaments.begin(), it, filaments.end());
    size_t changes = 0;
    for (const unsigned int filament : filaments) {
        if (has_loaded && filament != loaded)
            ++changes;
        loaded     = filament;
        has_loaded = true;
    }
    return changes;
}

} // namespace

MixedLayeringSharedCount mixed_layering_shared_tool_changes(const std::vector<std::vector<unsigned int>> &layer_filaments,
                                                           const std::vector<size_t>                     &anchors)
{
    assert(anchors.size() == layer_filaments.size());
    MixedLayeringSharedCount count;
    {
        unsigned int loaded     = 0;
        bool         has_loaded = false;
        for (const std::vector<unsigned int> &filaments : layer_filaments)
            count.without += pass_tool_changes(filaments, loaded, has_loaded);
    }
    unsigned int loaded     = 0;
    bool         has_loaded = false;
    for (size_t i = 0; i < layer_filaments.size();) {
        std::vector<unsigned int> group = layer_filaments[i];
        size_t                    j     = i + 1;
        for (; j < layer_filaments.size() && j < anchors.size() && anchors[j] == i; ++j)
            group.insert(group.end(), layer_filaments[j].begin(), layer_filaments[j].end());
        count.with += pass_tool_changes(std::move(group), loaded, has_loaded);
        i = j;
    }
    return count;
}

double mixed_layering_shared_clearance(double nozzle_diameter)
{
    return std::max(2., 3. * nozzle_diameter);
}

bool mixed_layering_hulls_clear(const Polygons &a, const Polygons &b, double clearance)
{
    if (a.empty() || b.empty())
        return true;
    // Each hull grown by the clearance (round joins: the Minkowski sum of a convex hull and a disc) must not reach the
    // other's hulls. Just under the clearance, so hulls exactly that far apart are clear.
    const Polygons grown = offset(a, float(scale_(clearance) - SCALED_EPSILON), ClipperLib::jtRound, scale_(0.01));
    return intersection(grown, b).empty();
}

bool mixed_layering_shared_printer_ok(size_t nozzles, bool bambu, bool tool_changer)
{
    return nozzles <= 1 || bambu || tool_changer;
}

} // namespace Slic3r
