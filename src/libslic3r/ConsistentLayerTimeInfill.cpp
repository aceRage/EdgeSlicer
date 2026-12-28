#include "ConsistentLayerTimeInfill.hpp"
#include "ConsistentLayerTime.hpp"
#include "ExtrusionEntity.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "GCode/WipeTowerEstimate.hpp"
#include "I18N.hpp"
#include "Layer.hpp"
#include "Model.hpp"
#include "Print.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>

#include <boost/format.hpp>

namespace Slic3r {

bool consistent_layer_time_infill_lines_pattern(InfillPattern pattern)
{
    switch (pattern) {
    case ipRectilinear:
    case ipAlignedRectilinear:
    case ipGrid:
    case ipCubic:
    case ipStars:
    case ipHoneycomb:
    case ipGyroid:
    case ipTpmsD:
    case ipTpmsFK:
    case ipCrossHatch: return true;
    default: return false;
    }
}

bool consistent_layer_time_infill_density_pattern(InfillPattern pattern) { return pattern == ipRectilinear || pattern == ipLine; }

void consistent_layer_time_infill_override(const PrintRegionConfig &region, int lines, float density, int &multiline, float &density_out)
{
    const int base_lines = std::max(1, region.fill_multiline.value);
    const int use_lines  = lines > 0 ? lines : base_lines;
    const float nominal  = density > 0.f ? density : density_out;
    multiline            = use_lines;
    density_out          = nominal * float(use_lines) / float(base_lines);
}

double consistent_layer_time_infill_time(const ConsistentLayerTimeInfillLayer &layer, const ConsistentLayerTimeInfillParams &params,
                                         int lines, double density)
{
    if (params.base_lines <= 0 || params.base_density <= 0.)
        return layer.t_layer;
    const double scale = double(lines) / double(params.base_lines) * density / params.base_density;
    return layer.t_layer + layer.t_sparse * (scale - 1.);
}

namespace {

// Lowers values so that neighbours differ by at most step (both directions): every value is the minimum of itself and
// its neighbours' values plus step.
template<typename T> void limit_changes(std::vector<T> &v, T step)
{
    for (size_t i = 1; i < v.size(); ++i)
        v[i] = std::min(v[i], T(v[i - 1] + step));
    for (size_t i = v.size(); i-- > 1;)
        v[i - 1] = std::min(v[i - 1], T(v[i] + step));
}

// Drops raises shorter than min_run layers that sit above both neighbours: the run is lowered to its higher neighbour.
template<typename T> void drop_short_raises(std::vector<T> &v, int min_run, T eps)
{
    if (min_run <= 1)
        return;
    for (int pass = 0; pass < 64; ++pass) {
        bool changed = false;
        for (size_t i = 0; i < v.size();) {
            size_t j = i;
            while (j + 1 < v.size() && std::abs(double(v[j + 1] - v[i])) <= double(eps))
                ++j;
            const bool has_left = i > 0, has_right = j + 1 < v.size();
            const T    left = has_left ? v[i - 1] : v[i], right = has_right ? v[j + 1] : v[i];
            if ((has_left || has_right) && int(j - i + 1) < min_run && v[i] > left + eps && v[i] > right + eps) {
                const T to = has_left && has_right ? std::max(left, right) : (has_left ? left : right);
                for (size_t k = i; k <= j; ++k)
                    v[k] = to;
                changed = true;
            }
            i = j + 1;
        }
        if (!changed)
            break;
    }
}

} // namespace

double consistent_layer_time_infill_aim(const ConsistentLayerTimeInfillParams &params)
{
    return params.target - std::max(0., params.reserve) - 0.5 * std::max(0., params.tolerance);
}

bool consistent_layer_time_infill_step_down(const ConsistentLayerTimeInfillParams &params, double t_base, double t_new, int &lines,
                                            double &density)
{
    const int    base_lines = std::max(1, params.base_lines);
    const double d0         = params.base_density;
    const double margin     = std::max(1., params.increment_margin);
    const double room       = consistent_layer_time_infill_aim(params) - t_base;
    if (d0 <= 0. || t_base + margin * (t_new - t_base) <= consistent_layer_time_infill_aim(params) + 1e-9)
        return false;
    const double scale = double(lines) / double(base_lines) * density / d0;
    // Time per unit of extra infill, as measured; the time grows with the infill amount.
    const double rate = scale > 1. + 1e-9 ? std::max(0., t_new - t_base) / (scale - 1.) : 0.;
    const auto   fits = [&](double sc) { return room > 0. && margin * rate * (sc - 1.) <= room + 1e-9; };
    const int    lines_before = lines;
    const double density_before = density;
    // Density first, down to the base; then the lines with the base density.
    if (density > d0 + 1e-6) {
        const double s = double(lines) / double(base_lines);
        double       d = d0;
        if (rate > 0. && room > 0.)
            d = std::floor(d0 * (room / (margin * rate) + 1.) / s * 100. + 1e-9) / 100.;
        density = std::max(d0, std::min(d, density - 0.01));
        if (fits(double(lines) / double(base_lines) * density / d0))
            return true;
        density = d0;
    }
    while (lines > base_lines && !fits(double(lines) / double(base_lines)))
        --lines;
    return lines != lines_before || std::abs(density - density_before) > 1e-9;
}

std::vector<ConsistentLayerTimeInfillChoice> plan_consistent_layer_time_infill(const std::vector<ConsistentLayerTimeInfillLayer> &layers,
                                                                               const ConsistentLayerTimeInfillParams &params)
{
    std::vector<ConsistentLayerTimeInfillChoice> out(layers.size());
    const int    base_lines = std::max(1, params.base_lines);
    const double d0         = params.base_density;
    for (size_t i = 0; i < layers.size(); ++i) {
        out[i].lines   = base_lines;
        out[i].density = d0;
        out[i].t_pred  = layers[i].t_layer;
        out[i].planned = layers[i].controlled;
    }
    if (params.target <= 0. || d0 <= 0. || layers.empty())
        return out;
    const double aim       = consistent_layer_time_infill_aim(params);
    const double margin    = std::max(1., params.increment_margin);
    const double eff_cap   = std::max(d0, params.max_effective_density);
    const auto   eligible  = [&](const ConsistentLayerTimeInfillLayer &l) { return l.controlled && l.t_sparse > 1e-6 && l.t_layer < aim; };

    // Lines: the most that keep the layer at or under the aim and the effective density under the cap.
    const int max_lines = std::clamp(std::min(params.max_lines, int(std::floor(base_lines * eff_cap / d0 + 1e-9))), base_lines, 5);
    std::vector<int> lines(layers.size(), base_lines);
    if (max_lines > base_lines)
        for (size_t i = 0; i < layers.size(); ++i)
            if (eligible(layers[i]))
                for (int m = max_lines; m > base_lines; --m)
                    if (layers[i].t_layer + margin * (consistent_layer_time_infill_time(layers[i], params, m, d0) - layers[i].t_layer) <= aim) {
                        lines[i] = m;
                        break;
                    }
    limit_changes(lines, 1);
    drop_short_raises(lines, params.min_run, 0);

    // Density, on top of the lines: whole percents, never above max_density or the effective cap.
    std::vector<double> density(layers.size(), d0);
    if (params.max_density > d0 + 1e-6)
        for (size_t i = 0; i < layers.size(); ++i) {
            if (!eligible(layers[i]))
                continue;
            const double s    = double(lines[i]) / double(base_lines);
            const double need = d0 * ((aim - layers[i].t_layer) / margin + layers[i].t_sparse) / (layers[i].t_sparse * s);
            const double d    = std::min({ need, params.max_density, eff_cap / s });
            density[i]        = std::max(d0, std::floor(d * 100. + 1e-9) / 100.);
        }
    limit_changes(density, std::max(0.01, params.density_step));
    drop_short_raises(density, params.min_run, 1e-6);

    for (size_t i = 0; i < layers.size(); ++i) {
        out[i].lines   = lines[i];
        out[i].density = density[i];
        out[i].t_pred  = consistent_layer_time_infill_time(layers[i], params, lines[i], density[i]);
    }
    return out;
}

namespace {

const ConfigOption *opt_of(const ConfigOptionResolver &config, const char *key) { return config.option(key); }

// The regions of the object that print sparse infill, by their config; empty when the object has none.
std::vector<const PrintRegionConfig *> sparse_regions(const PrintObject &object)
{
    std::vector<const PrintRegionConfig *> out;
    for (size_t i = 0; i < object.num_printing_regions(); ++i) {
        const PrintRegionConfig &cfg = object.printing_region(i).config();
        if (cfg.sparse_infill_density.value > 0.)
            out.push_back(&cfg);
    }
    return out;
}

} // namespace

bool consistent_layer_time_infill_requested(const ConfigOptionResolver &print_config, const PrintRegionConfig *region)
{
    const ConfigOption *mode    = opt_of(print_config, "consistent_layer_time");
    const ConfigOption *lines   = opt_of(print_config, "consistent_layer_time_infill_lines_max");
    const ConfigOption *density = opt_of(print_config, "consistent_layer_time_infill_density_max");
    if (mode == nullptr || !mode->getBool())
        return false;
    const int    base_lines   = region != nullptr ? std::max(1, region->fill_multiline.value) : 1;
    const double base_density = region != nullptr ? region->sparse_infill_density.value : 0.;
    return (lines != nullptr && lines->getInt() > base_lines) || (density != nullptr && density->getFloat() > base_density + 1e-6);
}

namespace {

using CltBlock  = ConsistentLayerTimeInfillBlock;
using CltBlocks = ConsistentLayerTimeInfillBlocks;

constexpr const char *CLT_LINES_KEY   = "consistent_layer_time_infill_lines_max";
constexpr const char *CLT_DENSITY_KEY = "consistent_layer_time_infill_density_max";

bool clt_bool(const ConfigOptionResolver &config, const char *key)
{
    const ConfigOption *opt = opt_of(config, key);
    return opt != nullptr && opt->getBool();
}

int clt_int(const ConfigOptionResolver &config, const char *key, int fallback)
{
    const ConfigOption *opt = opt_of(config, key);
    return opt != nullptr ? opt->getInt() : fallback;
}

double clt_float(const ConfigOptionResolver &config, const char *key, double fallback)
{
    const ConfigOption *opt = opt_of(config, key);
    return opt != nullptr ? opt->getFloat() : fallback;
}

InfillPattern clt_pattern(const ConfigOptionResolver &region)
{
    return InfillPattern(clt_int(region, "sparse_infill_pattern", int(ipCrossHatch)));
}

bool clt_has_rotation_template(const ConfigOptionResolver &region)
{
    const auto *opt = dynamic_cast<const ConfigOptionString *>(opt_of(region, "sparse_infill_rotate_template"));
    return opt != nullptr && !opt->value.empty();
}

// The pattern's name as the "Sparse infill pattern" list shows it.
std::string clt_pattern_label(InfillPattern pattern)
{
    const ConfigOptionDef *def = print_config_def.get("sparse_infill_pattern");
    if (def != nullptr && def->enum_keys_map != nullptr)
        for (size_t i = 0; i < def->enum_values.size() && i < def->enum_labels.size(); ++i)
            if (const auto it = def->enum_keys_map->find(def->enum_values[i]); it != def->enum_keys_map->end() && it->second == int(pattern))
                return _u8L(def->enum_labels[i].c_str());
    return {};
}

// text: translated by the caller. L() is not safe here: another file of the unity build may define it as a macro.
std::string clt_with_pattern(const std::string &text, InfillPattern pattern)
{
    return (boost::format(text) % clt_pattern_label(pattern)).str();
}

// The settings consistent_layer_time_infill_region_blocks() reads.
const t_config_option_keys &clt_region_keys()
{
    static const t_config_option_keys keys{ "sparse_infill_pattern", "sparse_infill_density", "sparse_infill_rotate_template",
                                            "infill_combination", "adaptive_infill_mode" };
    return keys;
}

// The region keys config sets, put on top of to. False when it sets none.
bool clt_apply_region_keys(DynamicPrintConfig &to, const ConfigBase &config)
{
    bool any = false;
    for (const std::string &key : clt_region_keys())
        if (const ConfigOption *opt = config.option(key); opt != nullptr) {
            to.set_key_value(key, opt->clone());
            any = true;
        }
    return any;
}

// print.objects() is not empty. region: the first region with sparse infill, whose settings the notice speaks of.
CltBlock clt_print_block(const Print &print, const PrintRegionConfig **region = nullptr)
{
    const PrintConfig                           &pc      = print.config();
    const std::vector<const PrintRegionConfig *> regions = sparse_regions(*print.objects().front());
    const PrintRegionConfig                     *first   = regions.empty() ? nullptr : regions.front();
    if (region != nullptr)
        *region = first;
    if (!consistent_layer_time_infill_requested(pc, first))
        return CltBlock::Off;
    if (const CltBlock block = consistent_layer_time_infill_print_block(pc); block != CltBlock::None)
        return block;
    // The mode itself does nothing (several filaments): it says so itself.
    if (consistent_layer_time_effective_target(pc, print.object_extruders()) <= 0.f || print.consistent_layer_time_filament_count() != 1)
        return CltBlock::Off;
    if (print.objects().size() != 1)
        return CltBlock::SeveralObjects;
    if (first == nullptr)
        return CltBlock::NoSparseInfill;
    for (const PrintRegionConfig *o : regions)
        if (o->sparse_infill_pattern.value != first->sparse_infill_pattern.value || o->fill_multiline.value != first->fill_multiline.value ||
            std::abs(o->sparse_infill_density.value - first->sparse_infill_density.value) > 1e-6 ||
            o->sparse_infill_rotate_template.value != first->sparse_infill_rotate_template.value)
            return CltBlock::MixedInfill;
    for (const PrintRegionConfig *o : regions)
        if (o->infill_combination.value)
            return CltBlock::InfillCombination;
    // One of the two asked for is enough.
    const CltBlocks blocks       = consistent_layer_time_infill_region_blocks(*first);
    const bool   want_lines   = pc.consistent_layer_time_infill_lines_max.value > std::max(1, first->fill_multiline.value);
    const bool   want_density = pc.consistent_layer_time_infill_density_max.value > first->sparse_infill_density.value + 1e-6;
    if ((want_lines && blocks.lines == CltBlock::None) || (want_density && blocks.density == CltBlock::None))
        return CltBlock::None;
    return want_lines ? blocks.lines : blocks.density;
}

} // namespace

ConsistentLayerTimeInfillBlock consistent_layer_time_infill_print_block(const ConfigOptionResolver &config)
{
    if (!clt_bool(config, "consistent_layer_time"))
        return CltBlock::Off;
    if (clt_bool(config, "spiral_mode"))
        return CltBlock::SpiralVase;
    if (clt_int(config, "print_sequence", int(PrintSequence::ByLayer)) == int(PrintSequence::ByObject))
        return CltBlock::ByObject;
    if (clt_float(config, "consistent_layer_time_target", 0.) <= 0.)
        return CltBlock::NoTarget;
    return CltBlock::None;
}

ConsistentLayerTimeInfillBlocks consistent_layer_time_infill_region_blocks(const ConfigOptionResolver &region)
{
    const InfillPattern pattern = clt_pattern(region);
    const double        density = clt_float(region, "sparse_infill_density", 0.);
    if (density <= 0.)
        return { CltBlock::NoSparseInfill, CltBlock::NoSparseInfill };
    if (density >= 100. - 1e-6)
        return { CltBlock::SolidInfill, CltBlock::SolidInfill };
    if (clt_bool(region, "infill_combination"))
        return { CltBlock::InfillCombination, CltBlock::InfillCombination };
    // Only the patterns that can be graded read the mode; on the others its row is hidden and its value does nothing.
    if (is_adaptive_infill_pattern(pattern) &&
        clt_int(region, "adaptive_infill_mode", int(AdaptiveInfillMode::Disabled)) != int(AdaptiveInfillMode::Disabled))
        return { CltBlock::AdaptiveDensity, CltBlock::AdaptiveDensity };
    CltBlocks out;
    if (!consistent_layer_time_infill_lines_pattern(pattern))
        out.lines = CltBlock::Pattern;
    if (!consistent_layer_time_infill_density_pattern(pattern))
        out.density = CltBlock::Pattern;
    else if (clt_has_rotation_template(region))
        out.density = CltBlock::RotationTemplate;
    return out;
}

ConsistentLayerTimeInfillBlocks consistent_layer_time_infill_page_blocks(const ConfigBase &process, const Model *model,
                                                                         const std::vector<const DynamicPrintConfig *> &plates)
{
    CltBlock print = consistent_layer_time_infill_print_block(process);
    if (print == CltBlock::SpiralVase || print == CltBlock::ByObject)
        for (const DynamicPrintConfig *plate : plates) {
            if (plate == nullptr)
                continue;
            DynamicPrintConfig config;
            for (const char *key : { "consistent_layer_time", "consistent_layer_time_target", "spiral_mode", "print_sequence" }) {
                const ConfigOption *opt = process.option(key);
                if (const ConfigOption *own = plate->option(key);
                    own != nullptr && (std::string(key) != "print_sequence" || own->getInt() != int(PrintSequence::ByDefault)))
                    opt = own;
                if (opt != nullptr)
                    config.set_key_value(key, opt->clone());
            }
            if (consistent_layer_time_infill_print_block(config) == CltBlock::None) {
                print = CltBlock::None;
                break;
            }
        }
    if (print != CltBlock::None)
        return { print, print };

    CltBlocks out = consistent_layer_time_infill_region_blocks(process);
    if (model == nullptr)
        return out;
    const auto usable = [&out]() { return out.lines == CltBlock::None && out.density == CltBlock::None; };
    const auto add    = [&out](const DynamicPrintConfig &config) {
        const CltBlocks blocks = consistent_layer_time_infill_region_blocks(config);
        if (blocks.lines == CltBlock::None)
            out.lines = CltBlock::None;
        if (blocks.density == CltBlock::None)
            out.density = CltBlock::None;
    };
    DynamicPrintConfig base;
    clt_apply_region_keys(base, process);
    for (const ModelObject *object : model->objects) {
        if (usable())
            break;
        // As region_config_from_model_volume(): the object, then the part or modifier, then the height range.
        DynamicPrintConfig object_config = base;
        if (clt_apply_region_keys(object_config, object->config.get()))
            add(object_config);
        std::vector<DynamicPrintConfig> parts{ object_config };
        for (const ModelVolume *volume : object->volumes)
            if (DynamicPrintConfig config = object_config; clt_apply_region_keys(config, volume->config.get())) {
                add(config);
                parts.emplace_back(std::move(config));
            }
        for (const auto &range : object->layer_config_ranges)
            for (DynamicPrintConfig config : parts)
                if (clt_apply_region_keys(config, range.second.get()))
                    add(config);
    }
    return out;
}

std::string consistent_layer_time_infill_field_note(ConsistentLayerTimeInfillBlock block, bool density, InfillPattern pattern)
{
    switch (block) {
    case CltBlock::SpiralVase: return _u8L("Greyed out: it does nothing in spiral vase mode.");
    case CltBlock::ByObject: return _u8L("Greyed out: it does nothing when printing by object.");
    case CltBlock::NoTarget: return _u8L("Greyed out: it needs a \"Target layer time\" above 0.");
    case CltBlock::NoSparseInfill: return _u8L("Greyed out: there is no sparse infill.");
    case CltBlock::SolidInfill: return _u8L("Greyed out: the sparse infill is already solid.");
    case CltBlock::InfillCombination: return _u8L("Greyed out: it does not work with \"Infill combination\".");
    case CltBlock::AdaptiveDensity: return _u8L("Greyed out: it does not work with \"Adaptive density\".");
    case CltBlock::Pattern:
        return density ? clt_with_pattern(_u8L("Greyed out: %1% can't change density per layer."), pattern) :
                         clt_with_pattern(_u8L("Greyed out: %1% takes no extra lines."), pattern);
    case CltBlock::RotationTemplate: return _u8L("Greyed out: the density can't change per layer with a rotation template.");
    default: return {};
    }
}

ConsistentLayerTimeInfillNotice consistent_layer_time_infill_region_notice(const ConfigOptionResolver &region, bool want_lines,
                                                                           bool want_density)
{
    const CltBlocks blocks = consistent_layer_time_infill_region_blocks(region);
    if ((!want_lines && !want_density) || (want_lines && blocks.lines == CltBlock::None) || (want_density && blocks.density == CltBlock::None))
        return {};
    // What stops both.
    switch (blocks.lines) {
    case CltBlock::NoSparseInfill:
        return { _u8L("Short layers get no extra infill: the object has no sparse infill."), "sparse_infill_density" };
    case CltBlock::SolidInfill:
        return { _u8L("Short layers get no extra infill: the sparse infill is already solid."), "sparse_infill_density" };
    case CltBlock::InfillCombination:
        return { _u8L("Short layers get no extra infill with \"Infill combination\" on. Turn it off to use the extra infill."),
                 "infill_combination" };
    case CltBlock::AdaptiveDensity:
        return { _u8L("Short layers get no extra infill with \"Adaptive density\" on. Turn it off to use the extra infill."),
                 "adaptive_infill_mode" };
    default: break;
    }
    const InfillPattern pattern = clt_pattern(region);
    // Only the density was raised, and the pattern takes lines.
    if (blocks.lines == CltBlock::None)
        return { clt_with_pattern(blocks.density == CltBlock::RotationTemplate ?
                                  _u8L("%1% with a rotation template can't change density per layer. Raise \"Up to this many infill lines\" "
                                    "instead.") :
                                  _u8L("%1% can't change density per layer. Raise \"Up to this many infill lines\" instead."),
                              pattern),
                 CLT_LINES_KEY };
    // Only the lines were raised, and the pattern takes density.
    if (blocks.density == CltBlock::None)
        return { clt_with_pattern(_u8L("%1% takes no extra lines. Raise \"Up to this infill density\" instead."), pattern), CLT_DENSITY_KEY };
    // Neither: a template is in the way of the density, of this pattern or of the one to change to.
    if (blocks.density == CltBlock::RotationTemplate)
        return { clt_with_pattern(_u8L("%1% with a rotation template takes neither extra lines nor a higher density. Remove the template for "
                                "density, or use Cross Hatch for lines."),
                              pattern),
                 "sparse_infill_rotate_template" };
    return { clt_with_pattern(clt_has_rotation_template(region) ?
                              _u8L("%1% takes neither extra lines nor a higher density. Use Cross Hatch for lines, or Rectilinear without the "
                                "rotation template for both.") :
                              _u8L("%1% takes neither extra lines nor a higher density. Use Cross Hatch for lines, or Rectilinear for both."),
                          pattern),
             "sparse_infill_pattern" };
}

ConsistentLayerTimeInfillNotice consistent_layer_time_infill_notice(const Print &print)
{
    if (print.objects().empty())
        return {};
    const PrintRegionConfig *region = nullptr;
    switch (clt_print_block(print, &region)) {
    case CltBlock::None:
    // The mode's own notices.
    case CltBlock::Off:
    case CltBlock::SpiralVase:
    case CltBlock::ByObject: return {};
    case CltBlock::NoTarget:
        return { _u8L("Short layers get no extra infill with the automatic target layer time. Set \"Target layer time\" above 0."),
                 "consistent_layer_time_target" };
    case CltBlock::SeveralObjects:
        return { _u8L("Short layers get extra infill only with one object on the plate for now."), CLT_LINES_KEY };
    case CltBlock::MixedInfill:
        return { _u8L("Short layers get no extra infill: every part of the object needs the same sparse infill pattern, density, "
                        "lines and rotation template."),
                 "sparse_infill_pattern" };
    // Another region than the first may have it on.
    case CltBlock::InfillCombination:
        return { _u8L("Short layers get no extra infill with \"Infill combination\" on. Turn it off to use the extra infill."),
                 "infill_combination" };
    case CltBlock::NoSparseInfill:
        return { _u8L("Short layers get no extra infill: the object has no sparse infill."), "sparse_infill_density" };
    default: break;
    }
    const PrintConfig &pc = print.config();
    return consistent_layer_time_infill_region_notice(*region,
                                                      pc.consistent_layer_time_infill_lines_max.value > std::max(1, region->fill_multiline.value),
                                                      pc.consistent_layer_time_infill_density_max.value >
                                                          region->sparse_infill_density.value + 1e-6);
}

namespace {

struct RoleTiming
{
    double speed = 50.;
    double accel = 1000.;
};

double stretch_time(double length, double speed, double accel)
{
    if (length <= 0. || speed <= 0.)
        return 0.;
    if (accel <= 0.)
        return length / speed;
    // Trapezoid from a stop to a stop: accelerate, cruise, decelerate (triangle when too short to reach the speed).
    const double ramp = speed * speed / accel;
    return length >= ramp ? length / speed + speed / accel : 2. * std::sqrt(length / accel);
}

// A polyline at one speed, stopping at its ends and at every corner sharper than 45 degrees (biased long: the printer
// takes moderate corners without a full stop).
double polyline_time(const Points &pts, double speed, double accel)
{
    if (pts.size() < 2)
        return 0.;
    double t = 0., run = 0.;
    for (size_t i = 1; i < pts.size(); ++i) {
        const Vec2d  d   = (pts[i] - pts[i - 1]).cast<double>();
        const double len = unscale<double>(d.norm());
        run += len;
        if (i + 1 < pts.size()) {
            const Vec2d  e  = (pts[i + 1] - pts[i]).cast<double>();
            const double nd = d.norm(), ne = e.norm();
            if (nd > 0. && ne > 0. && d.dot(e) / (nd * ne) < 0.7071) {
                t += stretch_time(run, speed, accel);
                run = 0.;
            }
        }
    }
    return t + stretch_time(run, speed, accel);
}

struct Predictor
{
    const PrintConfig       &pc;
    const PrintObjectConfig &oc;
    unsigned int             filament;
    double                   travel_speed   = 200.;
    double                   travel_accel   = 1000.;
    double                   retract_time   = 0.;
    double                   retract_min    = 1.;
    double                   max_volumetric = 0.;
    double                   machine_accel  = 0.;
    // The filament's own limits: its fastest print speed (mm/s, 0 = none) and its table of max flow by layer height.
    double                   max_print_speed = 0.;
    AdaptiveFlowTable        flow_table;
    FilamentOverhangOverride overhang_override;
    // Running state.
    bool                     has_pos = false;
    Point                    pos;
    double                   t_total  = 0.;
    double                   t_sparse = 0.;

    Predictor(const PrintConfig &pc, const PrintObjectConfig &oc, unsigned int filament) : pc(pc), oc(oc), filament(filament)
    {
        const auto first = [](const ConfigOptionFloats &o, double fallback) { return o.values.empty() ? fallback : o.values.front(); };
        travel_speed   = std::max(1., get_value_at(pc, pc.travel_speed, ConfigFlowDomain::Process, filament));
        machine_accel  = first(pc.machine_max_acceleration_extruding, 0.);
        const double default_accel = accel_or(get_value_at(pc, oc.default_acceleration, ConfigFlowDomain::Process, filament), 1000.);
        travel_accel   = accel_or(get_value_at(pc, oc.travel_acceleration, ConfigFlowDomain::Process, filament), default_accel);
        max_volumetric = get_value_at(pc, pc.filament_max_volumetric_speed, ConfigFlowDomain::Filament, filament);
        max_print_speed = ResolvedFilamentFlow::uncached_max_print_speed(pc, filament);
        flow_table      = ResolvedFilamentFlow::uncached_adaptive_table(pc, filament);
        overhang_override = filament_overhang_override(pc, filament);
        const double len    = first(pc.retraction_length, 0.);
        const double rspeed = first(pc.retraction_speed, 0.);
        const double dspeed = first(pc.deretraction_speed, 0.);
        if (len > 0. && rspeed > 0.)
            retract_time = len / rspeed + len / (dspeed > 0. ? dspeed : rspeed);
        retract_min = first(pc.retraction_minimum_travel, 1.);
    }

    double accel_or(double a, double fallback) const
    {
        double out = a > 0. ? a : fallback;
        if (machine_accel > 0.)
            out = std::min(out, machine_accel);
        return out;
    }

    RoleTiming timing(const PrintRegionConfig &rc, ExtrusionRole role, double mm3_per_mm, double height, bool small_loop, bool overhang_curve) const
    {
        const auto process = [&](const ConfigOptionFloats &o) { return get_value_at(pc, o, ConfigFlowDomain::Process, filament); };
        const double outer = process(rc.outer_wall_speed);
        const double inner = process(rc.inner_wall_speed);
        const double default_accel = accel_or(process(oc.default_acceleration), 1000.);
        RoleTiming rt;
        rt.accel = default_accel;
        switch (role) {
        case erExternalPerimeter:
            rt.speed = outer;
            rt.accel = accel_or(process(oc.outer_wall_acceleration), default_accel);
            break;
        case erPerimeter:
            rt.speed = inner;
            rt.accel = accel_or(process(oc.inner_wall_acceleration), default_accel);
            break;
        case erOverhangPerimeter:
        case erBridgeInfill:
        case erInternalBridgeInfill: rt.speed = std::min(outer, process(rc.bridge_speed)); break;
        case erInternalInfill: rt.speed = process(rc.sparse_infill_speed); break;
        case erSolidInfill:
        case erBottomSurface: rt.speed = process(rc.internal_solid_infill_speed); break;
        case erTopSolidInfill: rt.speed = process(rc.top_surface_speed); break;
        case erGapFill: rt.speed = process(rc.gap_infill_speed); break;
        default: rt.speed = inner; break;
        }
        double max_flow = max_volumetric;
        if (const double table_flow = flow_table.max_flow_at(height); table_flow > 0.)
            max_flow = max_flow > 0. ? std::min(max_flow, table_flow) : table_flow;
        const double flow_speed = max_flow > 0. && mm3_per_mm > 0. ? max_flow / mm3_per_mm : 0.;
        const bool   process_slowdown = get_value_at(pc, rc.enable_overhang_speed, ConfigFlowDomain::Process, filament);
        if (overhang_curve && process_slowdown && overhang_slowdown_enabled(overhang_override, process_slowdown)) {
            // Orca #18556: GCode::path_speed prints these walls at overhang_totally_speed. Its % is of the inner wall speed
            // within the flow and speed limits of the filament.
            double ref_speed = inner > 0. ? inner : flow_speed;
            if (flow_speed > 0.)
                ref_speed = std::min(ref_speed, flow_speed);
            if (max_print_speed > 0.)
                ref_speed = std::min(ref_speed, max_print_speed);
            const auto abs_speed = [&](const ConfigOptionFloatsOrPercents &o) {
                const FloatOrPercent v = get_value_at(pc, o, ConfigFlowDomain::Process, filament);
                return v.percent ? v.value * 0.01 * ref_speed : v.value;
            };
            const double curve = overhang_curve_speed(overhang_override, abs_speed(rc.overhang_totally_speed), ref_speed,
                                                      get_value_at(pc, rc.slowdown_for_curled_perimeters, ConfigFlowDomain::Process, filament),
                                                      overhang_bucket_speed(overhang_override, 3, abs_speed(rc.overhang_4_4_speed)));
            if (curve > 0.)
                rt.speed = curve;
        }
        if (small_loop && (role == erExternalPerimeter || role == erPerimeter)) {
            // GCode::extrude_loop: a loop no longer than the small perimeter threshold prints at small_perimeter_speed.
            const auto sp = get_value_at(pc, rc.small_perimeter_speed, ConfigFlowDomain::Process, filament);
            rt.speed      = sp.value == 0. ? outer * 0.5 : (sp.percent ? sp.value * 0.01 * outer : sp.value);
        }
        if (!(rt.speed > 0.))
            rt.speed = inner > 0. ? inner : 50.;
        if (flow_speed > 0.)
            rt.speed = std::min(rt.speed, flow_speed);
        if (max_print_speed > 0.)
            rt.speed = std::min(rt.speed, max_print_speed);
        return rt;
    }

    void travel_to(const Point &p)
    {
        if (has_pos) {
            const double dist = unscale<double>((p - pos).cast<double>().norm());
            if (dist > 1e-3) {
                t_total += stretch_time(dist, travel_speed, travel_accel);
                if (dist > retract_min)
                    t_total += retract_time;
            }
        }
        has_pos = true;
    }

    void path(const PrintRegionConfig &rc, const ExtrusionPath &path, bool small_loop)
    {
        const Points &pts = path.polyline.points;
        if (pts.size() < 2)
            return;
        travel_to(pts.front());
        const RoleTiming rt = timing(rc, path.role(), path.mm3_per_mm, path.height, small_loop,
                                         path.overhang_degree == FULLY_OVERHANGING_CURVE);
        const double     t  = polyline_time(pts, rt.speed, rt.accel);
        t_total += t;
        if (path.role() == erInternalInfill)
            t_sparse += t;
        pos = pts.back();
    }

    void paths(const PrintRegionConfig &rc, const ExtrusionPaths &paths, bool closed, bool small_loop)
    {
        // Marked as GCode marks them; only a wall with an overhang needs the copy.
        ExtrusionPaths marked;
        if (std::any_of(paths.begin(), paths.end(), [](const ExtrusionPath &p) { return p.role() == erOverhangPerimeter; })) {
            marked = paths;
            mark_fully_overhanging_curves(marked, closed);
        }
        for (const ExtrusionPath &p : marked.empty() ? paths : marked)
            path(rc, p, small_loop);
    }

    void entity(const PrintRegionConfig &rc, const ExtrusionEntity &e)
    {
        if (const auto *coll = dynamic_cast<const ExtrusionEntityCollection *>(&e)) {
            for (const ExtrusionEntity *child : coll->entities)
                if (child != nullptr)
                    entity(rc, *child);
        } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&e)) {
            const double threshold = get_value_at(pc, rc.small_perimeter_threshold, ConfigFlowDomain::Process, filament);
            const bool   small     = loop->length() <= SMALL_PERIMETER_LENGTH(threshold);
            paths(rc, loop->paths, true, small);
        } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&e)) {
            paths(rc, multi->paths, false, false);
        } else if (const auto *single = dynamic_cast<const ExtrusionPath *>(&e)) {
            if (single->role() == erOverhangPerimeter)
                paths(rc, { *single }, false, false);
            else
                path(rc, *single, false);
        }
    }
};

} // namespace

ConsistentLayerTimeInfillLayer consistent_layer_time_infill_predict(const Layer &layer, unsigned int filament)
{
    const PrintObject &object = *layer.object();
    Predictor          pred(object.print()->config(), object.config(), filament);
    for (const LayerRegion *layerm : layer.regions()) {
        const PrintRegionConfig &rc = layerm->region().config();
        pred.entity(rc, layerm->perimeters);
        pred.entity(rc, layerm->fills);
    }
    ConsistentLayerTimeInfillLayer out;
    out.t_layer  = pred.t_total;
    out.t_sparse = pred.t_sparse;
    return out;
}

std::vector<size_t> consistent_layer_time_infill_apply(PrintObject &object, ConsistentLayerTimeInfillState *state)
{
    const Print       &print = *object.print();
    const PrintConfig &pc    = print.config();
    const std::vector<const PrintRegionConfig *> regions = sparse_regions(object);
    if (regions.empty() || clt_print_block(print) != CltBlock::None)
        return {};
    const PrintRegionConfig              &rc     = *regions.front();
    const ConsistentLayerTimeInfillBlocks blocks = consistent_layer_time_infill_region_blocks(rc);
    const std::vector<unsigned int> filaments = print.object_extruders();
    const unsigned int              filament  = filaments.empty() ? 0u : filaments.front();

    ConsistentLayerTimeInfillParams params;
    params.target       = consistent_layer_time_effective_target(pc, filaments);
    params.tolerance    = pc.consistent_layer_time_tolerance.value;
    params.base_lines   = std::max(1, rc.fill_multiline.value);
    params.max_lines    = blocks.lines == CltBlock::None ?
                              std::max(params.base_lines, pc.consistent_layer_time_infill_lines_max.value) :
                              params.base_lines;
    params.base_density = rc.sparse_infill_density.value / 100.;
    params.max_density  = blocks.density == CltBlock::None ? pc.consistent_layer_time_infill_density_max.value / 100. : 0.;
    // The time tower's visit, which the slice does not hold yet: its wall and loops at the outer wall's speed (the
    // slowest the tower prints them at its normal pace; biased long) plus a second for the travel there and back.
    if (print.consistent_layer_time_tower()) {
        const WipeTowerFootprint fp = print.estimate_plate_wipe_tower_footprint(false);
        if (fp.depth > 0.) {
            const double loops = double(std::max(0, pc.consistent_layer_time_tower_loops.value) + 1);
            const double speed = std::max(1., get_value_at(pc, rc.outer_wall_speed, ConfigFlowDomain::Process, filament));
            params.reserve     = loops * 2. * (std::max(fp.width, 0.) + fp.depth) / speed + 1.;
        }
    }

    const size_t instances   = std::max<size_t>(1, object.instances().size());
    const size_t start_layer = size_t(std::max(2, pc.consistent_layer_time_start_layer.value));
    std::vector<ConsistentLayerTimeInfillLayer> layers(object.layers().size());
    for (size_t i = 0; i < object.layers().size(); ++i) {
        const Layer *layer = object.layers()[i];
        layers[i]          = consistent_layer_time_infill_predict(*layer, filament);
        layers[i].t_layer *= double(instances);
        layers[i].t_sparse *= double(instances);
        layers[i].controlled = layer->id() + 1 >= start_layer;
    }
    // The prediction reads short, so its increase counts twice (see increment_margin).
    params.increment_margin = 2.;
    const std::vector<ConsistentLayerTimeInfillChoice> plan = plan_consistent_layer_time_infill(layers, params);
    if (state) {
        state->params    = params;
        state->filament  = filament;
        state->instances = instances;
        state->t_base.assign(layers.size(), 0.);
        for (size_t i = 0; i < layers.size(); ++i)
            state->t_base[i] = layers[i].t_layer;
    }

    std::vector<size_t> changed;
    for (size_t i = 0; i < plan.size(); ++i) {
        Layer      *layer   = object.layers()[i];
        const bool  more_lines   = plan[i].lines != params.base_lines;
        const bool  more_density = plan[i].density > params.base_density + 1e-6;
        layer->clt_infill_lines   = more_lines ? plan[i].lines : 0;
        layer->clt_infill_density = more_density ? float(plan[i].density * 100.) : 0.f;
        layer->clt_infill_pred    = plan[i].planned ? float(plan[i].t_pred + params.reserve) : -1.f;
        if (more_lines || more_density)
            changed.push_back(i);
    }
    return changed;
}

std::vector<size_t> consistent_layer_time_infill_verify(PrintObject &object, const ConsistentLayerTimeInfillState &state,
                                                        const std::vector<size_t> &layers)
{
    const ConsistentLayerTimeInfillParams &params = state.params;
    std::vector<size_t>                    again;
    for (const size_t i : layers) {
        if (i >= object.layers().size() || i >= state.t_base.size())
            continue;
        Layer       *layer   = object.layers()[i];
        int          lines   = layer->clt_infill_lines > 0 ? layer->clt_infill_lines : params.base_lines;
        double       density = layer->clt_infill_density > 0.f ? double(layer->clt_infill_density) / 100. : params.base_density;
        const double t_new   = consistent_layer_time_infill_predict(*layer, state.filament).t_layer * double(state.instances);
        layer->clt_infill_pred = float(t_new + params.reserve);
        if (!consistent_layer_time_infill_step_down(params, state.t_base[i], t_new, lines, density))
            continue;
        const bool more_lines   = lines != params.base_lines;
        const bool more_density = density > params.base_density + 1e-6;
        layer->clt_infill_lines   = more_lines ? lines : 0;
        layer->clt_infill_density = more_density ? float(density * 100.) : 0.f;
        // Back on the base infill: its prediction is the one made before.
        layer->clt_infill_pred    = float((more_lines || more_density ? t_new : state.t_base[i]) + params.reserve);
        again.push_back(i);
    }
    return again;
}

} // namespace Slic3r
