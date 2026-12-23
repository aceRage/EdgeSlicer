#include "MixedSublayer.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "MixedFilament.hpp"
#include "LocalZOrderOptimizer.hpp"
#include "MixedFilamentConfigRemap.hpp"
#include "PrintConfig.hpp"
#include "Preset.hpp"
#include "Layer.hpp"
#include "Print.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <memory>
#include <numeric>
#include <set>
#include <sstream>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/log/trivial.hpp>

#include "nlohmann/json.hpp"

namespace Slic3r {

static constexpr double k_mixsub_eps = 1e-6;

// Defined here rather than in MixedFilament.cpp, which keeps Print.hpp out (its own struct RGB clashes with
// Color.hpp's).
unsigned int MixedFilamentManager::resolve_z_gradient(unsigned int       filament_id,
                                                      size_t             num_physical,
                                                      const PrintObject *object,
                                                      float              layer_print_z) const
{
    if (object == nullptr)
        return 0;
    const MixedFilament *mf = mixed_filament_from_id(filament_id, num_physical);
    if (mf == nullptr || !is_simple_gradient(*mf) || mf->distribution_mode == int(MixedFilament::SameLayerPointillisme) ||
        mf->distribution_mode == int(MixedFilament::ImageWeighted))
        return 0;
    if (mf->component_a < 1 || mf->component_a > num_physical || mf->component_b < 1 || mf->component_b > num_physical)
        return 0;
    // "Filament for Features": a colour-stop gradient that prints only walls on this layer (no region of the layer
    // has both its walls and its solid infill on the row, so the Local-Z plan has nothing of the row here: see
    // region_walls_only_on_mixed_row, PrintObjectSlice.cpp) follows all its stops on whole layers over the object's
    // height. A layer where a part (or paint) prints on the row keeps the rules below exactly as before.
    if (mf->has_gradient_stops()) {
        const auto &layers = object->layers();
        if (layers.empty())
            return 0;
        size_t target = 0;
        for (size_t i = 0; i < layers.size(); ++i)
            if (layers[i]->print_z <= double(layer_print_z) + 1e-3)
                target = i;
        bool row_planned_here = false;
        for (const LayerRegion *layerm : layers[target]->regions()) {
            if (layerm == nullptr || layerm->slices.empty())
                continue;
            const PrintRegionConfig &cfg = layerm->region().config();
            if (cfg.wall_filament.value == int(filament_id) && cfg.solid_infill_filament.value == cfg.wall_filament.value) {
                row_planned_here = true;
                break;
            }
        }
        if (!row_planned_here) {
            std::vector<double> heights;
            heights.reserve(layers.size());
            for (const Layer *layer : layers)
                heights.push_back(layer->height);
            const std::vector<unsigned int> picks = mixed_z_gradient_stop_layer_picks(*mf, num_physical, heights, target + 1);
            return target < picks.size() ? picks[target] : 0;
        }
    }
    // An object with a Local-Z sub-layer plan (painted, Subdivide / Ratio) prints its gradient through the plan. A
    // layer the plan leaves whole (a Ratio row's first layer, never split, as in Bambu Studio) takes the whole-layer
    // pick below, so the first layer prints the start component, as Bambu Studio's does.
    if (const std::vector<LocalZInterval> &intervals = object->local_z_intervals(); !intervals.empty()) {
        const auto it = std::find_if(intervals.begin(), intervals.end(), [layer_print_z](const LocalZInterval &interval) {
            return std::abs(interval.z_hi - double(layer_print_z)) <= 1e-3;
        });
        if (it == intervals.end() || it->has_mixed_paint)
            return 0;
    }
    const auto &layers = object->layers();
    if (layers.empty())
        return 0;
    // The object's layer at this height: the last one at or below it (a support layer between two object layers
    // takes the one below, as ToolOrdering's support stamping does).
    size_t              target = 0;
    std::vector<double> heights;
    heights.reserve(layers.size());
    for (size_t i = 0; i < layers.size(); ++i) {
        if (layers[i]->print_z <= double(layer_print_z) + 1e-3)
            target = i;
        heights.push_back(layers[i]->height);
    }
    // A custom curve (the curve editor) shapes the ramp; a row without one keeps the linear start -> end ramp
    // exactly as before.
    const std::vector<uint8_t> picks =
        mf->gradient_curve.size() >= 2 && !mf->has_gradient_stops() ?
            mixed_z_gradient_layer_picks([mf](double t) { return double(mf->gradient_ratio_a_at(float(t))); }, heights) :
            mixed_z_gradient_layer_picks(double(mf->gradient_start), double(mf->gradient_end), heights);
    return picks[target] != 0 ? mf->component_a : mf->component_b;
}

MixedSublayerMethod mixed_sublayer_effective_method(int row_method, bool enable_mixed_color_sublayer, bool local_z_mode, bool row_is_gradient)
{
    switch (row_method) {
    case int(MixedSublayerMethod::Cadence): return MixedSublayerMethod::Cadence;
    case int(MixedSublayerMethod::Subdivide): return MixedSublayerMethod::Subdivide;
    case int(MixedSublayerMethod::Ratio): return MixedSublayerMethod::Ratio;
    default: break;
    }
    if (local_z_mode)
        return MixedSublayerMethod::Subdivide;
    if (enable_mixed_color_sublayer)
        return MixedSublayerMethod::Ratio;
    return row_is_gradient ? MixedSublayerMethod::Subdivide : MixedSublayerMethod::Cadence;
}

bool mixed_sublayer_legacy_mode(const std::vector<MixedFilament> &rows, bool enable_mixed_color_sublayer)
{
    if (enable_mixed_color_sublayer)
        return false;
    return std::all_of(rows.begin(), rows.end(), [](const MixedFilament &mf) { return mf.sublayer_method == int(MixedSublayerMethod::Auto); });
}

std::vector<MixedRatioComponent> mixed_ratio_components(const MixedFilament &row, size_t num_physical, double gradient_t)
{
    std::vector<MixedRatioComponent> out;
    // A gradient share at exactly 0 or 1 keeps the zero-share component, so the planner still prints a pure
    // single-colour layer (and drains that component's carry) instead of falling back to the 50/50 cadence.
    // The component list of a gradient row is the same on every layer, so its carry-over stays aligned.
    bool keep_zero_share = false;
    const bool at_height = gradient_t >= 0. && gradient_t <= 1. && row.gradient_enabled;
    const std::vector<unsigned int> ids = row.has_gradient_stops() ? std::vector<unsigned int>() :
        MixedFilamentManager::decode_gradient_component_ids(row.gradient_component_ids, num_physical);
    if (row.has_gradient_stops()) {
        if (at_height) {
            for (const auto &[filament, share] : evaluate_mixed_gradient_stops(row.gradient_stops, row.gradient_stop_curves, float(gradient_t)))
                out.push_back({ filament, double(share), 0. });
            keep_zero_share = true;
        } else {
            for (const MixedGradientStop &s : row.gradient_stops)
                out.push_back({ s.filament, 1., 0. });
        }
    } else if (ids.size() >= 3) {
        std::vector<double> weights;
        {
            std::string token;
            for (const char c : row.gradient_component_weights + "/") {
                if (c >= '0' && c <= '9') {
                    token.push_back(c);
                } else if (!token.empty()) {
                    weights.push_back(double(std::max(0, std::atoi(token.c_str()))));
                    token.clear();
                }
            }
        }
        if (weights.size() != ids.size() || std::accumulate(weights.begin(), weights.end(), 0.) <= 0.)
            weights.assign(ids.size(), 1.);
        for (size_t i = 0; i < ids.size(); ++i)
            out.push_back({ ids[i], weights[i], 0. });
    } else {
        double share_b = double(std::clamp(row.mix_b_percent, 0, 100)) / 100.;
        if (at_height && row.component_a != row.component_b) {
            share_b         = 1. - std::clamp(double(row.gradient_ratio_a_at(float(gradient_t))), 0., 1.);
            keep_zero_share = true;
        }
        out.push_back({ row.component_a, 1. - share_b, 0. });
        out.push_back({ row.component_b, share_b, 0. });
    }

    // Drop invalid, duplicate and zero-share components, then normalize.
    std::vector<MixedRatioComponent> clean;
    for (const MixedRatioComponent &c : out) {
        if (c.extruder == 0 || (num_physical > 0 && c.extruder > num_physical) || (!keep_zero_share && c.ratio <= k_mixsub_eps))
            continue;
        auto it = std::find_if(clean.begin(), clean.end(), [&c](const MixedRatioComponent &o) { return o.extruder == c.extruder; });
        if (it != clean.end())
            it->ratio += c.ratio;
        else
            clean.push_back(c);
    }
    const double sum = std::accumulate(clean.begin(), clean.end(), 0., [](double s, const MixedRatioComponent &c) { return s + c.ratio; });
    if (clean.size() < 2 || sum <= k_mixsub_eps)
        return {};
    for (MixedRatioComponent &c : clean)
        c.ratio /= sum;
    return clean;
}

std::vector<unsigned int> mixed_z_gradient_stop_layer_picks(const MixedFilament &row, size_t num_physical,
                                                            const std::vector<double> &layer_heights, size_t count)
{
    const size_t              n_layers = layer_heights.size();
    const size_t              n_out    = std::min(count, n_layers);
    std::vector<unsigned int> picks(n_out, 0u);
    if (n_out == 0)
        return picks;
    // Height each filament was asked for so far, less the height it printed; aligned with `filaments`.
    std::vector<unsigned int> filaments;
    std::vector<double>       deficit;
    const double              n = double(n_layers);
    for (size_t i = 0; i < n_out; ++i) {
        const double h = std::max(0., layer_heights[i]);
        const double t = (2. * double(i) + 1.) / (2. * n);
        const std::vector<MixedRatioComponent> components = mixed_ratio_components(row, num_physical, t);
        if (components.empty())
            continue;
        for (const MixedRatioComponent &c : components) {
            auto it = std::find(filaments.begin(), filaments.end(), c.extruder);
            if (it == filaments.end()) {
                filaments.push_back(c.extruder);
                deficit.push_back(0.);
                it = filaments.end() - 1;
            }
            deficit[size_t(it - filaments.begin())] += c.ratio * h;
        }
        // The largest deficit prints the layer; ties go to the filament met first (the earlier stop).
        size_t best = 0;
        for (size_t k = 1; k < deficit.size(); ++k)
            if (deficit[k] > deficit[best] + k_mixsub_eps)
                best = k;
        picks[i] = filaments[best];
        deficit[best] -= h;
    }
    return picks;
}

std::vector<MixedRatioPass> plan_mixed_ratio_layer(const std::vector<MixedRatioComponent> &components,
                                                   double                                   layer_height,
                                                   bool                                     ascending_order,
                                                   MixedRatioRowState                      &state)
{
    std::vector<MixedRatioPass> passes;
    const size_t n = components.size();
    if (n == 0 || layer_height <= k_mixsub_eps)
        return passes;
    if (state.carry.size() != n)
        state.carry.assign(n, 0.);

    // A component at 0 % (a gradient outside its part of the height) must not keep a balance: left alone it
    // would surface later as a stray whole layer once the active components' wants dip below it (a grey layer
    // where orange starts giving way to yellow). Hand it to the active components by their share, so the
    // carries still sum to what they did.
    {
        double active_sum = 0.;
        double orphaned   = 0.;
        for (size_t i = 0; i < n; ++i) {
            if (components[i].ratio > k_mixsub_eps)
                active_sum += components[i].ratio;
            else {
                orphaned += state.carry[i];
                state.carry[i] = 0.;
            }
        }
        if (active_sum > k_mixsub_eps && orphaned != 0.)
            for (size_t i = 0; i < n; ++i)
                if (components[i].ratio > k_mixsub_eps)
                    state.carry[i] += orphaned * components[i].ratio / active_sum;
    }

    std::vector<double> want(n);
    for (size_t i = 0; i < n; ++i)
        want[i] = components[i].ratio * layer_height + state.carry[i];

    // Components that reach their floor. Scaling the eligible wants up to the layer height can only grow them,
    // but carries can make the sum exceed the layer height, so re-check after scaling until it settles.
    std::vector<uint8_t> eligible(n, 0);
    for (size_t i = 0; i < n; ++i)
        eligible[i] = want[i] + k_mixsub_eps >= std::max(components[i].min_height, k_mixsub_eps) ? 1 : 0;

    std::vector<double> height(n, 0.);
    for (size_t guard = 0; guard <= n; ++guard) {
        double sum = 0.;
        for (size_t i = 0; i < n; ++i)
            if (eligible[i])
                sum += want[i];
        if (sum <= k_mixsub_eps)
            break;
        bool changed = false;
        std::fill(height.begin(), height.end(), 0.);
        for (size_t i = 0; i < n; ++i)
            if (eligible[i])
                height[i] = layer_height * want[i] / sum;
        // Drop the smallest pass that a down-scale pushed under its floor, then rescale.
        size_t worst = n;
        for (size_t i = 0; i < n; ++i)
            if (eligible[i] && height[i] + k_mixsub_eps < components[i].min_height &&
                (worst == n || height[i] < height[worst]))
                worst = i;
        if (worst != n) {
            eligible[worst] = 0;
            changed         = true;
        }
        if (!changed)
            break;
    }

    size_t eligible_count = size_t(std::count(eligible.begin(), eligible.end(), uint8_t(1)));
    if (eligible_count == 0) {
        // Revert to cadence: the whole layer goes to the component owed the most (never one at 0 %).
        size_t best = n;
        for (size_t i = 0; i < n; ++i)
            if (components[i].ratio > k_mixsub_eps && (best == n || want[i] > want[best] + k_mixsub_eps))
                best = i;
        if (best == n)
            best = 0;
        std::fill(height.begin(), height.end(), 0.);
        height[best] = layer_height;
    }

    for (size_t i = 0; i < n; ++i)
        state.carry[i] = want[i] - height[i];

    // Order.
    std::vector<size_t> order;
    for (size_t i = 0; i < n; ++i)
        if (height[i] > k_mixsub_eps)
            order.push_back(i);
    std::sort(order.begin(), order.end(), [&components](size_t l, size_t r) { return components[l].extruder < components[r].extruder; });
    if (!ascending_order && state.last_extruder != 0) {
        // Rotate so the component that ended the previous layer starts this one; with it absent, start at the
        // first component above it in cyclic ascending order.
        auto it = std::find_if(order.begin(), order.end(), [&](size_t i) { return components[i].extruder >= state.last_extruder; });
        if (it != order.end())
            std::rotate(order.begin(), it, order.end());
    }

    double z_sum = 0.;
    for (size_t k = 0; k < order.size(); ++k) {
        const size_t i = order[k];
        const double h = (k + 1 == order.size()) ? layer_height - z_sum : height[i];
        passes.push_back({ components[i].extruder, h });
        z_sum += h;
    }
    if (!passes.empty())
        state.last_extruder = passes.back().extruder;
    return passes;
}

bool reorder_mixed_ratio_passes_to_start(std::vector<MixedRatioPass> &passes, unsigned int first_extruder, MixedRatioRowState &state)
{
    if (passes.size() < 2 || first_extruder == 0 || passes.front().extruder == first_extruder)
        return false;
    std::vector<unsigned int> extruders;
    for (const MixedRatioPass &p : passes)
        extruders.push_back(p.extruder);
    const std::vector<unsigned int> ordered = LocalZOrderOptimizer::order_bucket_extruders(extruders, int(first_extruder));
    if (ordered.size() != passes.size() || ordered.front() != first_extruder)
        return false;
    std::vector<MixedRatioPass> out;
    out.reserve(passes.size());
    for (unsigned int e : ordered)
        for (const MixedRatioPass &p : passes)
            if (p.extruder == e) {
                out.push_back(p);
                break;
            }
    if (out.size() != passes.size())
        return false;
    passes              = std::move(out);
    state.last_extruder = passes.back().extruder;
    return true;
}

MixedRatioBandPlan plan_mixed_ratio_band(const std::vector<MixedRatioComponent> &components,
                                         double                                   band_height,
                                         double                                   swallowed_height,
                                         bool                                     ascending_order,
                                         MixedRatioRowState                      &state)
{
    MixedRatioBandPlan out;
    const MixedRatioRowState saved = state;
    out.passes = plan_mixed_ratio_layer(components, band_height, ascending_order, state);
    if (out.passes.empty())
        return out;
    if (swallowed_height <= k_mixsub_eps || out.passes.front().height + k_mixsub_eps >= swallowed_height) {
        out.split = out.passes.size() > 1;
        return out;
    }
    // Start with the first pass, in the planned (cyclic) order, that reaches above the swallowed layers.
    for (size_t k = 1; k < out.passes.size(); ++k)
        if (out.passes[k].height + k_mixsub_eps >= swallowed_height) {
            std::rotate(out.passes.begin(), out.passes.begin() + std::ptrdiff_t(k), out.passes.end());
            state.last_extruder = out.passes.back().extruder;
            out.split           = true;
            out.rotated         = true;
            return out;
        }
    // No pass is tall enough: the band prints whole, by the component owed the most.
    state = saved;
    const size_t n = components.size();
    if (state.carry.size() != n)
        state.carry.assign(n, 0.);
    size_t              best = 0;
    std::vector<double> want(n);
    for (size_t i = 0; i < n; ++i) {
        want[i] = components[i].ratio * band_height + state.carry[i];
        if (want[i] > want[best] + k_mixsub_eps)
            best = i;
    }
    for (size_t i = 0; i < n; ++i)
        state.carry[i] = want[i] - (i == best ? band_height : 0.);
    state.last_extruder = components[best].extruder;
    out.passes          = { MixedRatioPass{ components[best].extruder, band_height } };
    out.split           = false;
    return out;
}

MixedDiameterMismatch mixed_ratio_diameter_mismatch(const std::vector<unsigned int> &components, const std::vector<double> &nozzle_by_filament)
{
    MixedDiameterMismatch out;
    auto nozzle = [&nozzle_by_filament](unsigned int id) -> double {
        return (id >= 1 && id <= nozzle_by_filament.size()) ? nozzle_by_filament[id - 1] : 0.;
    };
    for (size_t i = 0; i < components.size(); ++i)
        for (size_t j = i + 1; j < components.size(); ++j) {
            const double da = nozzle(components[i]);
            const double db = nozzle(components[j]);
            if (da > 0. && db > 0. && std::abs(da - db) > 1e-4) {
                out.filament_a = components[i];
                out.filament_b = components[j];
                out.diameter_a = da;
                out.diameter_b = db;
                return out;
            }
        }
    return out;
}

size_t mixed_ratio_toolchanges_per_layer(size_t component_count, bool ascending_order, bool with_wipe_tower)
{
    if (component_count < 2)
        return 0;
    const size_t changes = ascending_order ? component_count : component_count - 1;
    return with_wipe_tower ? 2 * changes : changes;
}

float mixed_ratio_toolchange_purge_volume(bool same_nozzle, float flush_volume, float flush_multiplier, float prime_volume)
{
    if (same_nozzle)
        return std::max(prime_volume, flush_volume * flush_multiplier);
    return prime_volume;
}

// ---- Bambu Studio 3MF import --------------------------------------------------------------------------------

bool BambuMixedSlots::any_mixed() const
{
    return std::any_of(is_mixed.begin(), is_mixed.end(), [](bool b) { return b; });
}

static std::vector<std::string> mixsub_split_trimmed(const std::string &s, char sep)
{
    std::vector<std::string> out;
    std::stringstream        ss(s);
    std::string              tok;
    while (std::getline(ss, tok, sep)) {
        size_t lo = 0, hi = tok.size();
        while (lo < hi && Slic3r::is_ascii_space(static_cast<unsigned char>(tok[lo])))
            ++lo;
        while (hi > lo && Slic3r::is_ascii_space(static_cast<unsigned char>(tok[hi - 1])))
            --hi;
        out.push_back(tok.substr(lo, hi - lo));
    }
    return out;
}

static bool mixsub_parse_double(const std::string &s, double &out)
{
    if (s.empty())
        return false;
    try {
        size_t used = 0;
        out = std::stod(s, &used);
        return used == s.size() && std::isfinite(out);
    } catch (...) {
        return false;
    }
}

static bool mixsub_json_bool(const nlohmann::json &v)
{
    if (v.is_boolean())
        return v.get<bool>();
    if (v.is_number())
        return v.get<double>() != 0.;
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        return s == "1" || s == "true" || s == "True";
    }
    return false;
}

bool parse_bambu_mixed_slots_json(const std::string &json_text, BambuMixedSlots &out)
{
    out = BambuMixedSlots();
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(json_text);
    } catch (...) {
        return false;
    }
    if (!j.is_object())
        return false;
    auto strings = [&j](const char *key, std::vector<std::string> &dst) {
        auto it = j.find(key);
        if (it == j.end() || !it->is_array())
            return;
        for (const auto &v : *it)
            dst.push_back(v.is_string() ? v.get<std::string>() : v.dump());
    };
    auto bools = [&j](const char *key, std::vector<bool> &dst) {
        auto it = j.find(key);
        if (it == j.end() || !it->is_array())
            return;
        for (const auto &v : *it)
            dst.push_back(mixsub_json_bool(v));
    };
    bools("filament_is_mixed", out.is_mixed);
    strings("filament_mixed_components", out.components);
    strings("filament_mixed_sublayer_ratios", out.ratios);
    bools("filament_mixed_gradient", out.gradient);
    strings("filament_mixed_gradient_range", out.gradient_range);
    strings("filament_mixed_gradient_curve", out.gradient_curve);
    bools("filament_mixed_gradient_per_part", out.gradient_per_part);
    return true;
}

// Per-filament keys of a project config: filament preset options and anything named filament_*. Compatibility
// conditions are per preset, not per slot.
static bool mixsub_is_per_filament_key(const std::string &key)
{
    if (boost::starts_with(key, "compatible_"))
        return false;
    if (boost::starts_with(key, "filament_") || key == "default_filament_colour")
        return true;
    static const std::set<std::string> filament_keys = [] {
        const std::vector<std::string> &opts = Preset::filament_options();
        return std::set<std::string>(opts.begin(), opts.end());
    }();
    return filament_keys.count(key) != 0;
}

// Keep the entries of `opt` whose index is in `keep`, in order.
static void mixsub_keep_vector_entries(ConfigOptionVectorBase &opt, const std::vector<size_t> &keep)
{
    std::unique_ptr<ConfigOption> src(opt.clone());
    for (size_t dst = 0; dst < keep.size(); ++dst)
        opt.set_at(src.get(), dst, keep[dst]);
    opt.resize(keep.size());
}

BambuMixedImportResult convert_bambu_mixed_slots(DynamicPrintConfig &config, const BambuMixedSlots &slots)
{
    BambuMixedImportResult result;
    if (!slots.any_mixed())
        return result;

    const size_t n = slots.is_mixed.size();
    const auto  *colours = config.option<ConfigOptionStrings>("filament_colour");
    if (colours == nullptr || colours->values.size() != n) {
        BOOST_LOG_TRIVIAL(warning) << "Bambu mixed filament import skipped: filament_is_mixed has " << n
                                   << " slots, filament_colour has " << (colours ? colours->values.size() : 0);
        return result;
    }

    std::vector<size_t> physical_slots;
    for (size_t i = 0; i < n; ++i)
        if (!slots.is_mixed[i])
            physical_slots.push_back(i);
    if (physical_slots.size() < 2) {
        BOOST_LOG_TRIVIAL(warning) << "Bambu mixed filament import skipped: fewer than two physical filaments";
        return result;
    }

    result.old_slot_count     = n;
    result.new_physical_count = physical_slots.size();
    result.id_remap.assign(n + 1, 0u);
    for (size_t k = 0; k < physical_slots.size(); ++k)
        result.id_remap[physical_slots[k] + 1] = unsigned(k + 1);
    for (size_t i = 0; i < n; ++i)
        if (slots.is_mixed[i])
            result.removed_slots.push_back(i);

    // 1. The new physical colours, then the mixed manager as a load of this project will rebuild it.
    std::vector<std::string> new_colours;
    for (size_t slot : physical_slots)
        new_colours.push_back(colours->values[slot]);
    MixedFilamentManager mgr;
    mgr.auto_generate(new_colours);
    std::string existing;
    if (const auto *defs = config.option<ConfigOptionString>("mixed_filament_definitions"))
        existing = defs->value;
    if (!existing.empty())
        mgr.load_custom_entries(existing, new_colours);

    // 2. One Edge row per Bambu mixed slot.
    std::vector<std::pair<size_t, size_t>> slot_to_row; // (old 0-based slot, row index)
    for (size_t i = 0; i < n; ++i) {
        if (!slots.is_mixed[i])
            continue;
        const std::string comp_str = i < slots.components.size() ? slots.components[i] : std::string();
        std::vector<unsigned int> comps;
        bool                      bad = false;
        for (const std::string &tok : mixsub_split_trimmed(comp_str, ',')) {
            double v = 0.;
            if (!mixsub_parse_double(tok, v) || v < 1. || v > double(n) || v != std::floor(v)) {
                bad = true;
                break;
            }
            const unsigned int mapped = result.id_remap[size_t(v)];
            if (mapped == 0) { // a component that is itself a mixed slot
                bad = true;
                break;
            }
            if (std::find(comps.begin(), comps.end(), mapped) == comps.end())
                comps.push_back(mapped);
        }
        if (bad || comps.size() < 2) {
            BOOST_LOG_TRIVIAL(warning) << "Bambu mixed filament import: slot " << (i + 1) << " has unusable components \"" << comp_str
                                       << "\", dropped";
            continue;
        }

        std::vector<double> ratios;
        for (const std::string &tok : mixsub_split_trimmed(i < slots.ratios.size() ? slots.ratios[i] : std::string(), ',')) {
            double v = 0.;
            if (!mixsub_parse_double(tok, v) || v < 0.) {
                ratios.clear();
                break;
            }
            ratios.push_back(v);
        }
        if (ratios.size() != comps.size() || std::accumulate(ratios.begin(), ratios.end(), 0.) <= k_mixsub_eps)
            ratios.assign(comps.size(), 1.);
        const double ratio_sum = std::accumulate(ratios.begin(), ratios.end(), 0.);

        const size_t before = mgr.mixed_filaments().size();
        const int    mix_b  = comps.size() == 2 ? int(std::lround(100. * ratios[1] / ratio_sum)) : 50;
        mgr.add_custom_filament(comps[0], comps[1], mix_b, new_colours);
        if (mgr.mixed_filaments().size() == before) {
            BOOST_LOG_TRIVIAL(warning) << "Bambu mixed filament import: no room for slot " << (i + 1) << ", dropped";
            continue;
        }
        MixedFilament &row = mgr.mixed_filaments().back();
        row.component_a     = comps[0];
        row.component_b     = comps[1];
        row.sublayer_method = int(MixedSublayerMethod::Auto);
        if (comps.size() >= 3) {
            row.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids(comps);
            std::string weights;
            for (size_t k = 0; k < ratios.size(); ++k) {
                if (k)
                    weights += '/';
                weights += std::to_string(int(std::lround(100. * ratios[k] / ratio_sum)));
            }
            row.gradient_component_weights = weights;
        }
        const bool gradient = i < slots.gradient.size() && slots.gradient[i] && comps.size() == 2;
        if (gradient) {
            const std::vector<std::string> range = mixsub_split_trimmed(i < slots.gradient_range.size() ? slots.gradient_range[i] : std::string(), ',');
            double start = MixedFilament::k_default_gradient_dominant, end = MixedFilament::k_default_gradient_minority;
            if (range.size() == 2) {
                double s = 0., e = 0.;
                if (mixsub_parse_double(range[0], s) && mixsub_parse_double(range[1], e)) {
                    start = s;
                    end   = e;
                }
            }
            start = std::clamp(start, 0.01, 0.99);
            end   = std::clamp(end, 0.01, 0.99);
            // Custom curve ("x,y|x,y|..."; x = height, y = the first component's share, the same
            // convention as gradient_range). A curve whose ends are equal is still a real gradient.
            const std::string curve_str = i < slots.gradient_curve.size() ? slots.gradient_curve[i] : std::string();
            const MixedGradientCurve curve = decode_bambu_gradient_curve(curve_str);
            const bool has_curve = curve.size() >= 2 && !mixed_gradient_curve_is_linear(curve);
            if (has_curve) {
                row.gradient_enabled = true;
                row.gradient_curve   = curve;
                row.gradient_start   = std::clamp(curve.front().y, 0.01f, 0.99f);
                row.gradient_end     = std::clamp(curve.back().y, 0.01f, 0.99f);
            } else {
                if (curve.size() >= 2) { // a straight-line curve is just a range
                    start = std::clamp(double(curve.front().y), 0.01, 0.99);
                    end   = std::clamp(double(curve.back().y), 0.01, 0.99);
                }
                if (std::abs(start - end) >= double(MixedFilament::k_min_gradient_difference)) {
                    row.gradient_enabled = true;
                    row.gradient_start   = float(start);
                    row.gradient_end     = float(end);
                }
            }
            if (!curve_str.empty() && curve.empty())
                result.notices.push_back("Bambu Studio mixed filament " + std::to_string(i + 1) +
                                         ": unreadable gradient curve, imported as a linear gradient");
            row.gradient_per_part = row.gradient_enabled && i < slots.gradient_per_part.size() && slots.gradient_per_part[i];
        }
        slot_to_row.emplace_back(i, mgr.mixed_filaments().size() - 1);
    }
    mgr.refresh_display_colors(new_colours);

    for (const auto &[slot, row_idx] : slot_to_row)
        result.id_remap[slot + 1] = mgr.filament_id_from_mixed_index(row_idx, new_colours.size());

    // 3. Remove the mixed slots from every per-filament array.
    std::vector<size_t> keep = physical_slots;
    // Per extruder-variant arrays (Bambu Studio's filament_extruder_variant layout) hold one entry per (filament,
    // variant); filament_self_index names the 1-based filament of each entry (P3, P1 review follow-up).
    std::vector<size_t> keep_by_self;
    size_t              self_size = 0;
    if (const auto *self = config.option<ConfigOptionInts>("filament_self_index"); self != nullptr && self->values.size() != n) {
        bool valid = !self->values.empty();
        for (int v : self->values)
            valid &= v >= 1 && size_t(v) <= n;
        if (valid) {
            self_size = self->values.size();
            for (size_t i = 0; i < self_size; ++i)
                if (!slots.is_mixed[size_t(self->values[i] - 1)])
                    keep_by_self.push_back(i);
        }
    }
    for (const std::string &key : config.keys()) {
        ConfigOption *raw = config.optptr(key);
        auto         *vec = dynamic_cast<ConfigOptionVectorBase *>(raw);
        if (vec == nullptr)
            continue;
        const size_t size = vec->size();
        if (key == "flush_volumes_matrix") {
            // One n x n block per extruder: drop the row and the column of each mixed slot.
            if (size == 0 || size % (n * n) != 0)
                continue;
            std::vector<size_t> keep_matrix;
            for (size_t block = 0; block < size / (n * n); ++block)
                for (size_t r : physical_slots)
                    for (size_t c : physical_slots)
                        keep_matrix.push_back(block * n * n + r * n + c);
            mixsub_keep_vector_entries(*vec, keep_matrix);
        } else if (key == "flush_volumes_vector") {
            if (size != 2 * n)
                continue;
            std::vector<size_t> keep_pairs;
            for (size_t s : physical_slots) {
                keep_pairs.push_back(2 * s);
                keep_pairs.push_back(2 * s + 1);
            }
            mixsub_keep_vector_entries(*vec, keep_pairs);
        } else if (key == "different_settings_to_system" || key == "inherits_group") {
            // [process, filament 1..n, printer]
            if (size != n + 2)
                continue;
            std::vector<size_t> keep_presets { 0 };
            for (size_t s : physical_slots)
                keep_presets.push_back(s + 1);
            keep_presets.push_back(n + 1);
            mixsub_keep_vector_entries(*vec, keep_presets);
        } else if (size == n && mixsub_is_per_filament_key(key)) {
            mixsub_keep_vector_entries(*vec, keep);
        } else if (self_size > 0 && size == self_size && mixsub_is_per_filament_key(key)) {
            mixsub_keep_vector_entries(*vec, keep_by_self);
        }
        // Other per-variant arrays are left alone without a valid filament_self_index to name their filaments.
    }
    // filament_self_index names filaments by their 1-based id: renumber it to the new physical ids.
    if (auto *self = config.option<ConfigOptionInts>("filament_self_index"))
        for (int &v : self->values)
            if (v >= 1 && size_t(v) < result.id_remap.size() && result.id_remap[size_t(v)] != 0 &&
                result.id_remap[size_t(v)] <= result.new_physical_count)
                v = int(result.id_remap[size_t(v)]);

    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    // Process-level feature filaments (wall_filament, support_filament, ...) follow the same remap.
    size_t total = result.new_physical_count;
    for (unsigned int mapped : result.id_remap)
        total = std::max(total, size_t(mapped));
    remap_dynamic_config_feature_filament_ids(config, result.id_remap, total);
    result.converted = true;
    BOOST_LOG_TRIVIAL(info) << "Bambu mixed filament import: " << n << " slots -> " << result.new_physical_count << " physical + "
                            << slot_to_row.size() << " mixed rows";
    return result;
}

unsigned int bambu_mixed_remap_id(const BambuMixedImportResult &result, int old_id)
{
    if (old_id <= 0 || size_t(old_id) >= result.id_remap.size())
        return 0;
    return result.id_remap[size_t(old_id)];
}

// ---- Bambu Studio 3MF export --------------------------------------------------------------------------------

// A share as Bambu Studio writes it: up to four decimals, no trailing zeros ("0.7", "0.25", "1").
static std::string mixsub_format_share(double v)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.4f", std::clamp(v, 0., 1.));
    std::string s(buf);
    while (!s.empty() && s.back() == '0')
        s.pop_back();
    if (!s.empty() && s.back() == '.')
        s.pop_back();
    return s.empty() ? std::string("0") : s;
}

static bool mixsub_config_bool(const DynamicPrintConfig &config, const char *key)
{
    const auto *opt = config.option<ConfigOptionBool>(key);
    return opt != nullptr && opt->value;
}

BambuMixedExport expand_bambu_mixed_slots(DynamicPrintConfig &config, unsigned int max_used_id)
{
    BambuMixedExport out;
    auto *colours_opt = config.option<ConfigOptionStrings>("filament_colour");
    if (colours_opt == nullptr || colours_opt->values.size() < 2)
        return out;
    const std::vector<std::string> colours = colours_opt->values;
    const size_t                   n       = colours.size();

    MixedFilamentManager mgr;
    mgr.auto_generate(colours);
    if (const auto *defs = config.option<ConfigOptionString>("mixed_filament_definitions"); defs != nullptr && !defs->value.empty())
        mgr.load_custom_entries(defs->value, colours);

    const bool enable_sublayer = mixsub_config_bool(config, "enable_mixed_color_sublayer");
    const bool local_z_mode    = mixsub_config_bool(config, "dithering_local_z_mode");

    // The enabled rows in virtual id order, with the source slot of their per-filament entries (component A).
    struct Slot
    {
        const MixedFilament *row;
        unsigned int         source; // 1-based physical id the slot copies
    };
    std::vector<Slot> mixed;
    for (size_t idx = 0; idx < mgr.mixed_filaments().size(); ++idx) {
        const unsigned int vid = mgr.filament_id_from_mixed_index(idx, n);
        if (vid == 0)
            continue;
        if (vid > max_used_id)
            break;
        if (vid != n + mixed.size() + 1) { // virtual ids enumerate enabled rows in order; never write a shifted slot
            BOOST_LOG_TRIVIAL(warning) << "Bambu export: mixed row " << idx << " has virtual id " << vid << ", expected " << (n + mixed.size() + 1);
            return BambuMixedExport();
        }
        const MixedFilament &row = mgr.mixed_filaments()[idx];
        // A row Bambu Studio cannot take (a damaged two-colour row, or fewer than two usable components) ends the
        // export of mixed slots: the rows after it would land on the wrong slot ids.
        const bool multi = MixedFilamentManager::decode_gradient_component_ids(row.gradient_component_ids, n).size() >= 3;
        const bool valid = multi ? mixed_ratio_components(row, n).size() >= 2
                                 : (row.component_a >= 1 && row.component_a <= n && row.component_b >= 1 && row.component_b <= n &&
                                    row.component_a != row.component_b);
        if (!valid) {
            out.notes.push_back("mixed filament " + std::to_string(vid) +
                                " has no valid filament pair; it and the mixed filaments after it are not written");
            break;
        }
        mixed.push_back({ &row, row.component_a });
    }
    if (mixed.empty())
        return out;
    const size_t m     = mixed.size();
    const size_t total = n + m;

    out.any            = true;
    out.physical_count = n;
    out.mixed_count    = m;
    out.slots.is_mixed.assign(total, false);
    out.slots.components.assign(total, std::string());
    out.slots.ratios.assign(total, std::string());
    out.slots.gradient.assign(total, false);
    out.slots.gradient_range.assign(total, std::string());
    out.slots.gradient_curve.assign(total, std::string());
    out.slots.gradient_per_part.assign(total, false);

    size_t ratio_rows = 0, other_rows = 0;
    for (size_t k = 0; k < m; ++k) {
        const MixedFilament &row  = *mixed[k].row;
        const size_t         slot = n + k;
        const unsigned int   vid  = unsigned(slot + 1);
        out.slots.is_mixed[slot]  = true;

        std::vector<unsigned int> ids = MixedFilamentManager::decode_gradient_component_ids(row.gradient_component_ids, n);
        std::string               components, ratios;
        if (ids.size() >= 3) {
            // The components as the planner sees them: repeated ids merged, zero shares dropped.
            const std::vector<MixedRatioComponent> comps = mixed_ratio_components(row, n);
            for (size_t i = 0; i < comps.size(); ++i) {
                components += (i ? "," : "") + std::to_string(comps[i].extruder);
                ratios += (i ? "," : "") + mixsub_format_share(comps[i].ratio);
            }
        } else {
            const int mix_b = std::clamp(row.mix_b_percent, 0, 100);
            components      = std::to_string(row.component_a) + "," + std::to_string(row.component_b);
            ratios          = mixsub_format_share(double(100 - mix_b) / 100.) + "," + mixsub_format_share(double(mix_b) / 100.);
        }
        out.slots.components[slot] = components;
        out.slots.ratios[slot]     = ratios;

        const bool gradient = row.gradient_enabled && row.component_a != row.component_b && ids.size() < 3;
        if (gradient) {
            out.slots.gradient[slot]       = true;
            out.slots.gradient_range[slot] = mixsub_format_share(double(row.gradient_start)) + "," + mixsub_format_share(double(row.gradient_end));
            MixedGradientCurve curve = normalize_mixed_gradient_curve(row.gradient_curve);
            if (row.has_gradient_stops()) {
                // Bambu Studio gradients have two colours: keep the first transition, then hold the second colour.
                const MixedGradientStops              first_two(row.gradient_stops.begin(), row.gradient_stops.begin() + 2);
                const std::vector<MixedGradientCurve> first_curve(row.gradient_stop_curves.begin(),
                                                                  row.gradient_stop_curves.begin() + std::min<size_t>(1, row.gradient_stop_curves.size()));
                curve = mixed_gradient_stops_to_curve(first_two, first_curve);
                out.notes.push_back("mixed filament " + std::to_string(vid) + ": Bambu Studio gradients have two colours, only the first " +
                                    "transition of its " + std::to_string(row.gradient_stops.size()) + "-colour gradient is exported");
            }
            if (curve.size() >= 2 && !mixed_gradient_curve_is_linear(curve))
                out.slots.gradient_curve[slot] = encode_bambu_gradient_curve(curve);
            out.slots.gradient_per_part[slot] = row.gradient_per_part;
        }

        const MixedSublayerMethod method = mixed_sublayer_effective_method(row.sublayer_method, enable_sublayer, local_z_mode, gradient);
        const bool exact_mix = row.manual_pattern.empty() && row.distribution_mode != int(MixedFilament::SameLayerPointillisme) &&
                               row.distribution_mode != int(MixedFilament::ImageWeighted);
        if (method == MixedSublayerMethod::Ratio)
            ++ratio_rows;
        else
            ++other_rows;
        if (method == MixedSublayerMethod::Subdivide)
            out.notes.push_back("mixed filament " + std::to_string(vid) + ": Subdivide Mix Layer has no Bambu Studio equivalent, exported as " +
                                std::string(enable_sublayer ? "a mixed color sublayer" : "whole-layer cadence"));
        if (!exact_mix)
            out.notes.push_back("mixed filament " + std::to_string(vid) +
                                ": its pattern, pointillism or image distribution has no Bambu Studio equivalent, exported as its mix ratio");
    }
    out.sublayer = ratio_rows > 0;
    if (ratio_rows > 0 && other_rows > 0)
        out.notes.push_back("Bambu Studio splits every mixed filament or none: rows that print whole layers in EdgeSlicer are split there too");

    // The per-filament arrays gain one entry per mixed slot (a copy of its first component's), the flush matrix a
    // row and a column.
    std::vector<size_t> source_of(total);
    for (size_t s = 0; s < n; ++s)
        source_of[s] = s;
    for (size_t k = 0; k < m; ++k)
        source_of[n + k] = size_t(mixed[k].source - 1);
    for (const std::string &key : config.keys()) {
        auto *vec = dynamic_cast<ConfigOptionVectorBase *>(config.optptr(key));
        if (vec == nullptr || vec->size() == 0)
            continue;
        const size_t        size = vec->size();
        std::vector<size_t> take;
        if (key == "flush_volumes_matrix") {
            if (size % (n * n) != 0)
                continue;
            for (size_t block = 0; block < size / (n * n); ++block)
                for (size_t r = 0; r < total; ++r)
                    for (size_t c = 0; c < total; ++c)
                        take.push_back(block * n * n + source_of[r] * n + source_of[c]);
            mixsub_keep_vector_entries(*vec, take);
            // A slot never flushes into itself.
            if (auto *floats = dynamic_cast<ConfigOptionFloats *>(vec))
                for (size_t block = 0; block < size / (n * n); ++block)
                    for (size_t r = n; r < total; ++r)
                        floats->values[block * total * total + r * total + r] = 0.;
            continue;
        }
        if (key == "flush_volumes_vector") {
            if (size != 2 * n)
                continue;
            for (size_t s = 0; s < total; ++s) {
                take.push_back(2 * source_of[s]);
                take.push_back(2 * source_of[s] + 1);
            }
        } else if (key == "different_settings_to_system" || key == "inherits_group") {
            if (size != n + 2)
                continue;
            take.push_back(0);
            for (size_t s = 0; s < total; ++s)
                take.push_back(source_of[s] + 1);
            take.push_back(n + 1);
        } else if (mixsub_is_per_filament_key(key) && size % n == 0) {
            const size_t g = size / n; // entries per filament (extruder variants)
            for (size_t s = 0; s < total; ++s)
                for (size_t j = 0; j < g; ++j)
                    take.push_back(source_of[s] * g + j);
        } else
            continue;
        mixsub_keep_vector_entries(*vec, take);
    }
    if (auto *col = config.option<ConfigOptionStrings>("filament_colour"); col != nullptr && col->values.size() == total)
        for (size_t k = 0; k < m; ++k)
            if (!mixed[k].row->display_color.empty())
                col->values[n + k] = mixed[k].row->display_color;
    // Edge keeps its rows in mixed_filament_definitions; Bambu Studio reads the slots instead.
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(""));
    return out;
}

} // namespace Slic3r
