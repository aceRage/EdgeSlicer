#pragma once

// EDGE (consistent layer time PR 10, tests/design_consistent_layer_time.md 6.7, path 1): spend a short layer's missing
// time on more sparse infill instead of on the time tower or a wait. Decided at slice time (PrintObject::infill()),
// before the exact layer time exists, from a prediction of each layer's time; the G stage (CoolingBuffer's solver)
// still trims what the prediction missed.
//
// Two controls, both add-only and opt-in:
//  - Line multiplier (consistent_layer_time_infill_lines_max): each sparse infill line printed as m lines side by side.
//    EdgeSlicer's multiline infill keeps the amount of infill when fill_multiline goes up (each pattern widens its cell
//    by the line count), so the layer's choice sets fill_multiline = m AND multiplies the density by m / m0 (m0 = the
//    region's own fill_multiline): the cells keep their size, so the line centres stay where every other layer has
//    them, and the layer prints m / m0 times the infill (design D16).
//  - Density (consistent_layer_time_infill_density_max), after the lines: only for patterns whose lines cross the layer
//    below (Rectilinear, Line; no rotate template), at most 5 points of change between neighbouring layers.
//
// Never raises a layer that is not short: a layer is only given more infill while its predicted time stays at or under
// the aim (target - tower reserve - half the tolerance). The prediction is biased long (stops at every sharp corner).

#include <cstddef>
#include <string>
#include <vector>

#include "PrintConfig.hpp"

namespace Slic3r {

class Layer;
class Model;
class Print;
class PrintObject;

// Patterns whose multiline infill keeps its line centres when fill_multiline and the density grow together. Not the
// octree patterns (adaptive cubic, support cubic, lightning: their octree reads the object's fill_multiline once), not
// 3D honeycomb (its multiline also sets the Z period), not the lateral ones and not the zig-zag family (no multiline).
bool consistent_layer_time_infill_lines_pattern(InfillPattern pattern);
// Patterns whose every layer crosses the one below (the base class's 90 degree turn per layer), so a density change does
// not break how the lines stack.
bool consistent_layer_time_infill_density_pattern(InfillPattern pattern);

// The sparse infill a region prints on a layer with the layer's choice (Layer::clt_infill_lines / clt_infill_density):
// multiline and density (percent) are the region's own on entry. lines 0 / density 0 = the region's own. The density is
// scaled by lines / the region's fill_multiline, which keeps the cells (see above).
void consistent_layer_time_infill_override(const PrintRegionConfig &region, int lines, float density, int &multiline, float &density_out);

struct ConsistentLayerTimeInfillLayer
{
    // The mode controls this layer (start layer and above).
    bool   controlled = false;
    // Predicted layer time with the base infill, and the part of it that is sparse infill, seconds.
    double t_layer  = 0.;
    double t_sparse = 0.;
};

struct ConsistentLayerTimeInfillParams
{
    double target    = 0.;
    double tolerance = 2.;
    // Predicted time of the parts of a layer the slice does not hold yet: the time tower's visit at its normal speed.
    double reserve   = 0.;
    // The region's own fill_multiline and the most lines allowed.
    int    base_lines = 1;
    int    max_lines  = 1;
    // Densities as fractions. max_density <= base_density: no density change.
    double base_density = 0.15;
    double max_density  = 0.;
    // Largest density change between neighbouring layers (fraction), and the effective density cap (density x lines /
    // base_lines; above it lines would touch, and TPMS-FK caps its period there).
    double density_step          = 0.05;
    double max_effective_density = 0.9;
    // A raise lasting fewer layers than this, between lower neighbours, is dropped (no flip-flop of the structure).
    int    min_run = 3;
    // The predicted increase of a layer's time counts this many times against the aim: the prediction reads short
    // (measured on the X1C cone and Benchy: 20-40 % under the G-code's own layer time, more on crosshatch's raised layers).
    double increment_margin = 1.;
};

struct ConsistentLayerTimeInfillChoice
{
    int    lines   = 1;
    // Nominal density (fraction, before the lines scaling).
    double density = 0.;
    // Predicted layer time with this choice.
    double t_pred  = 0.;
    bool   planned = false;
};

// The time the layer is predicted to take with `lines` and `density` (nominal fraction).
double consistent_layer_time_infill_time(const ConsistentLayerTimeInfillLayer &layer, const ConsistentLayerTimeInfillParams &params,
                                         int lines, double density);

// One choice per layer (in the order given: consecutive layers of one object). Layers not controlled, without sparse
// infill or not short of the aim keep the base. Lines change by at most one between neighbours, the density by at most
// density_step, and short raises are dropped; every adjustment only lowers a choice, so no layer's prediction goes over
// the aim.
std::vector<ConsistentLayerTimeInfillChoice> plan_consistent_layer_time_infill(const std::vector<ConsistentLayerTimeInfillLayer> &layers,
                                                                               const ConsistentLayerTimeInfillParams &params);

// What keeps the extra lines or the higher density from acting. One rule for the slicer, its notice and the settings page
// (which greys the fields), so they cannot disagree.
enum class ConsistentLayerTimeInfillBlock
{
    None,
    // The mode is off or does nothing here (it says so itself), or the range is not above the infill's own.
    Off,
    SpiralVase,
    ByObject,
    NoTarget,
    SeveralObjects,
    MixedInfill,
    NoSparseInfill,
    SolidInfill,
    InfillCombination,
    AdaptiveDensity,
    // The sparse infill pattern, or for the density the rotation template on a pattern that could change it.
    Pattern,
    RotationTemplate,
};

struct ConsistentLayerTimeInfillBlocks
{
    ConsistentLayerTimeInfillBlock lines   = ConsistentLayerTimeInfillBlock::None;
    ConsistentLayerTimeInfillBlock density = ConsistentLayerTimeInfillBlock::None;
};

// By the print's own settings (mode, target, spiral vase, print sequence).
ConsistentLayerTimeInfillBlock consistent_layer_time_infill_print_block(const ConfigOptionResolver &config);
// By the sparse infill settings of one region.
ConsistentLayerTimeInfillBlocks consistent_layer_time_infill_region_blocks(const ConfigOptionResolver &region);
// For the two fields of the Process page. A field is usable while the process itself or any object, part, modifier or
// height range of the project can use it: the fields exist on the Process page only, so an object with its own pattern
// must not be locked out by the process's. plates: the plates' own settings (print sequence, spiral vase), read the same
// way. What blocks a field is told from the process's settings.
ConsistentLayerTimeInfillBlocks consistent_layer_time_infill_page_blocks(const ConfigBase &process, const Model *model,
                                                                         const std::vector<const DynamicPrintConfig *> &plates);
// Why a field is greyed, translated, for its tooltip; empty for None and Off.
std::string consistent_layer_time_infill_field_note(ConsistentLayerTimeInfillBlock block, bool density, InfillPattern pattern);

// The notice for a sparse infill that cannot do what is asked of it (more lines, a higher density), translated: names the
// pattern and the way out. Empty when at least one of the two asked for acts, or none is asked for. opt_key: the setting
// to jump to.
struct ConsistentLayerTimeInfillNotice
{
    std::string text;
    std::string opt_key;
};
ConsistentLayerTimeInfillNotice consistent_layer_time_infill_region_notice(const ConfigOptionResolver &region, bool want_lines,
                                                                           bool want_density);
// The notice of Print::validate: why the infill range does nothing on a print where it is set. Empty when it acts, is not
// set, or the mode itself is off (which has its own notice).
ConsistentLayerTimeInfillNotice consistent_layer_time_infill_notice(const Print &print);
// The range is set at all (more lines or a higher density than the region's own): the condition for the notice and for
// invalidating the infill when the mode's keys change.
bool consistent_layer_time_infill_requested(const ConfigOptionResolver &print_config, const PrintRegionConfig *region);

// Predicted time of a layer (with the base infill, as just filled) and of its sparse infill, seconds, for one instance.
ConsistentLayerTimeInfillLayer consistent_layer_time_infill_predict(const Layer &layer, unsigned int filament);

// PrintObject::infill(), after the layers are filled with their own infill: plans the layers and stores each choice in
// the layer. Returns the layers to fill again. Nothing when the range does not act.
// What apply() decided from, for verify().
struct ConsistentLayerTimeInfillState
{
    ConsistentLayerTimeInfillParams params;
    unsigned int                    filament  = 0;
    size_t                          instances = 1;
    // Predicted time of each layer with the base infill (all instances), seconds.
    std::vector<double>             t_base;
};

// The aim a layer's predicted time is held under: target less the tower's reserve and half the tolerance.
double consistent_layer_time_infill_aim(const ConsistentLayerTimeInfillParams &params);

// After a raised layer was filled again: t_new is its predicted time with the new fills. Keeps the choice when
// t_base + margin x (t_new - t_base) stays at or under the aim; otherwise lowers the density, then the lines, to what the
// measured increase allows. Returns true when it lowered something.
bool consistent_layer_time_infill_step_down(const ConsistentLayerTimeInfillParams &params, double t_base, double t_new, int &lines,
                                            double &density);

std::vector<size_t> consistent_layer_time_infill_apply(PrintObject &object, ConsistentLayerTimeInfillState *state = nullptr);

// Predicts the layers filled again from their new fills, lowers the choice where it reads over the aim and returns the
// layers to fill once more (empty when every choice holds).
std::vector<size_t> consistent_layer_time_infill_verify(PrintObject &object, const ConsistentLayerTimeInfillState &state,
                                                        const std::vector<size_t> &layers);

} // namespace Slic3r
