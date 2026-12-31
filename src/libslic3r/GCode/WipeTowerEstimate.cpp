#include "WipeTowerEstimate.hpp"

#include "ToolOrdering.hpp"
#include "WipeTower.hpp"
#include "WipeTower2.hpp"
#include "WipeTowerInterface.hpp"
#include "MixedLayeringTower.hpp"
#include "../BoundingBox.hpp"
#include "../ClipperUtils.hpp"
#include "../Config.hpp"
#include "../ConsistentLayerTime.hpp"
#include "../ExPolygon.hpp"
#include "../Geometry/ConvexHull.hpp"
#include "../Line.hpp"
#include "../PlateBedTypes.hpp"
#include "../PrintConfig.hpp"
#include "../ToolSlots.hpp"
#include "../libslic3r.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <set>
#include <sstream>

namespace Slic3r {

// Every caller today declares all these keys, but the signature accepts any ConfigBase: fall
// back to the key's declared default, never to a hand-copied constant.
static const ConfigOption *option_of(const ConfigBase &config, const char *key)
{
    if (const ConfigOption *opt = config.option(key); opt != nullptr)
        return opt;
    if (const ConfigDef *def = config.def(); def != nullptr)
        if (const ConfigOptionDef *opt_def = def->get(key); opt_def != nullptr)
            return opt_def->default_value.get();
    return nullptr;
}

WipeTowerType resolve_wipe_tower_type(const ConfigBase &config)
{
    // printer_model is what the CLI keys its Bambu Lab detection on; the GUI's vendor flag
    // agrees for every shipped profile.
    if (const auto *model = dynamic_cast<const ConfigOptionString *>(config.option("printer_model"));
        model != nullptr && model->value.compare(0, 9, "Bambu Lab") == 0)
        return WipeTowerType::Type1;
    // By value, not by concrete type: a static PrintConfig holds ConfigOptionEnum<T>, a
    // DynamicConfig built from presets holds ConfigOptionEnumGeneric, and both answer getInt().
    const ConfigOption *type = option_of(config, "wipe_tower_type");
    return type != nullptr ? WipeTowerType(type->getInt()) : WipeTowerType::Type2;
}

double wipe_tower_rotation_deg(const ConfigBase &config)
{
    if (resolve_wipe_tower_type(config) == WipeTowerType::Type1)
        return 0.;
    const ConfigOption *angle = option_of(config, "wipe_tower_rotation_angle");
    return angle != nullptr ? angle->getFloat() : 0.;
}

BoundingBoxf wipe_tower_rotated_extents(double width, double depth, double margin, double angle_deg)
{
    const Vec2d corners[] = { { -margin, -margin }, { width + margin, -margin }, { width + margin, depth + margin }, { -margin, depth + margin } };
    if (std::abs(angle_deg) <= EPSILON)
        return BoundingBoxf(corners[0], corners[2]);
    const Eigen::Rotation2Dd rot(angle_deg * PI / 180.);
    BoundingBoxf             box;
    for (const Vec2d &corner : corners)
        box.merge(Vec2d(rot * corner));
    return box;
}

Polygon estimate_wipe_tower_first_layer_outline(const ConfigBase &config, WipeTowerType tower_type, double width, double depth, double height)
{
    // Type1 ignores the cone option. The wall type is read by value: a preset-shaped config
    // holds it as ConfigOptionEnumGeneric, which a cast to ConfigOptionEnum<T> cannot see.
    const ConfigOption *wall_type  = option_of(config, "wipe_tower_wall_type");
    const ConfigOption *cone_angle = option_of(config, "wipe_tower_cone_angle");
    const bool          cone       = tower_type == WipeTowerType::Type2 && wall_type != nullptr &&
                         wall_type->getInt() == int(WipeTowerWallType::wtwCone) && cone_angle != nullptr;
    return WipeTower2::cone_base_polygon(width, depth, height, cone ? cone_angle->getFloat() : 0.);
}

// How far the brim of a rib tower without the fillet reaches past the box around its ribs, on each side. A rib ends in a
// square corner that points out of the box, and the brim is an offset with mitred corners (the generators' brim loops and
// Print::_make_wipe_tower()'s outline), so it reaches past the corner by more than its width. Measured with that offset on
// the corner of a rib at 45 degrees, where it reaches farthest; a tower's ribs lie close to it, as the body is squared.
static double square_rib_brim_reach(double brim_width)
{
    if (brim_width <= EPSILON)
        return brim_width;
    const coord_t  half = scaled<coord_t>(10.);
    const Polygon  rib({ { -half, 0 }, { 0, -half }, { half, 0 }, { 0, half } });
    const Polygons brim = offset(rib, float(scale_(brim_width)));
    return brim.empty() ? brim_width : std::max(brim_width, unscaled<double>(get_extents(brim).max.x() - half));
}

WipeTowerFootprint estimate_wipe_tower_footprint(const ConfigBase &config, WipeTowerType tower_type, const std::vector<unsigned int> &filament_ids, double layer_height, double max_object_height, bool plate_tower, double purge_factor)
{
    WipeTowerFootprint footprint;
    footprint.height = max_object_height;
    const size_t filaments_cnt = filament_ids.size();
    if (filaments_cnt == 0 || layer_height < EPSILON)
        return footprint;

    auto opt_float = [&config](const char *key) {
        const ConfigOption *opt = option_of(config, key);
        return opt != nullptr ? opt->getFloat() : 0.;
    };
    auto opt_bool = [&config](const char *key) {
        const ConfigOption *opt = option_of(config, key);
        return opt != nullptr && opt->getBool();
    };
    auto opt_enum = [&config](const char *key, int fallback) {
        const ConfigOption *opt = option_of(config, key);
        return opt != nullptr ? opt->getInt() : fallback;
    };
    auto floats_of = [&config](const char *key) { return dynamic_cast<const ConfigOptionFloats *>(option_of(config, key)); };

    auto float_at = [&floats_of](const char *key, unsigned int id, double fallback) {
        const auto *opt = floats_of(key);
        return (opt != nullptr && !opt->values.empty()) ? opt->get_at(id) : fallback;
    };
    auto int_at = [&config](const char *key, unsigned int id, int fallback) {
        const auto *opt = dynamic_cast<const ConfigOptionInts *>(option_of(config, key));
        return (opt != nullptr && !opt->values.empty()) ? opt->get_at(id) : fallback;
    };

    // Both planners size every layer, so the tower has to fit its thinnest one: the first layer
    // when it is printed thinner than the rest.
    const double first_layer_height  = opt_float("initial_layer_print_height");
    const double object_layer_height = layer_height;
    if (first_layer_height > EPSILON)
        layer_height = std::min(layer_height, first_layer_height);

    const bool   type1            = tower_type == WipeTowerType::Type1;
    const double width            = opt_float("prime_tower_width");
    const double prime_volume     = opt_float("prime_volume");
    // Type1 spaces its purge lines by prime_tower_infill_gap (Orca #10780), Type2 by wipe_tower_extra_spacing.
    const double extra_spacing    = opt_float((type1 && config.option("prime_tower_infill_gap") != nullptr) ?
                                                  "prime_tower_infill_gap" :
                                                  "wipe_tower_extra_spacing") /
                                 100.;
    const double rib_width        = opt_float("wipe_tower_rib_width");
    const double extra_rib_length = opt_float("wipe_tower_extra_rib_length");
    const auto  *nozzle_opt       = floats_of("nozzle_diameter");
    const double nozzle_diameter  = (nozzle_opt != nullptr && !nozzle_opt->values.empty()) ? nozzle_opt->values.front() : 0.4;
    const bool   dual_nozzle      = nozzle_opt != nullptr && nozzle_opt->values.size() == 2;
    // filament_prime_volume (Bambu Studio 2.9.1, Orca #10780) is read on Bambu Lab printers, as the planner does
    // (Print::_make_wipe_tower; the H3C is one); other printers prime the process prime_volume.
    const auto  *printer_model    = dynamic_cast<const ConfigOptionString *>(config.option("printer_model"));
    const bool   bbl_printer      = printer_model != nullptr && printer_model->value.compare(0, 9, "Bambu Lab") == 0;
    const auto  *rack_counts      = dynamic_cast<const ConfigOptionInts *>(option_of(config, "extruder_max_nozzle_count"));
    const bool   hotend_rack      = opt_bool("handle_hotend_as_extruder") ||
                                 (nozzle_opt != nullptr && nozzle_opt->values.size() == 1 && rack_counts != nullptr &&
                                  rack_counts->values.size() == 1 && rack_counts->values.front() > 1);
    const bool   rib_wall         = opt_enum("wipe_tower_wall_type", int(WipeTowerWallType::wtwRectangle)) == int(WipeTowerWallType::wtwRib);
    const bool   smooth_timelapse = opt_enum("timelapse_type", int(TimelapseType::tlTraditional)) == int(TimelapseType::tlSmooth);
    const bool   wrapping         = opt_bool("enable_wrapping_detection");
    // Reasons a tower is printed with no tool change to purge for: the ones that stop
    // normalize_fdm_2 clearing enable_prime_tower. Its mixed-filament case is not modelled.
    // Edge (consistent layer time PR 4): the single-filament time tower, a tower on every layer (Type 1 or Type 2).
    const bool   time_tower       = consistent_layer_time_tower_possible(config, filaments_cnt);
    const bool   need_wipe_tower  = smooth_timelapse || wrapping || time_tower;

    // Fewer than two filaments cannot make a tool change, so only wrapping detection or smooth
    // timelapse print a tower then. The flush volume is no proof of one: it is read from the
    // matrix of every configured slot, nonzero even when a single one of them is used.
    if (filaments_cnt < 2 && !need_wipe_tower)
        return footprint;

    // A tower printed for one of the reasons above has no tool change to purge for; both
    // planners give it the idle depth below and nothing more.
    const size_t purge_count = filaments_cnt > 1 ? (dual_nozzle ? filaments_cnt : filaments_cnt - 1) : 0;

    // Orca #17953: Type2 purges one volume per tool change, at least the filament's minimal purge
    // (WipeTower2 takes the larger of the two), and nothing for the filament change length: only
    // Type1 rams that, and Type1 sizes itself from the per-filament plan below, where the volume
    // only decides whether a tower exists.
    double purge_volume = prime_volume;
    for (const unsigned int id : filament_ids)
        purge_volume = std::max(purge_volume, float_at("filament_minimal_purge_on_wipe_tower", id, 0.));
    double volume = purge_volume * double(purge_count);
    // Single-extruder multi-material purges the flush matrix instead of the prime volume.
    const bool semm_flush = opt_bool("purge_in_prime_tower") && opt_bool("single_extruder_multi_material");
    if (semm_flush)
        volume = WipeTower2::estimate_semm_flush_volume(config, filaments_cnt);
    // Mixed layer heights with a prime tower (mixed_layering_purge_factor()): the worst tower layer holds purge_factor
    // times the tool changes of one layer. Each purge below, its ramming and the volume grow by it. The generator lays each
    // tool change's rows on their own and rounds them up, which one larger purge does not, so the depth also gets one row
    // per extra tool change (mixed_rows below). Untouched at 1: the plates whose objects share one layer height.
    const bool mixed_layering = purge_factor > 1. + 1e-9;
    if (mixed_layering) {
        // The single-extruder multi-material flush estimate charges 0.6 of a flush to each of n filaments, 1.2 flushes per
        // change at two filaments but less than the n - 1 changes a layer makes beyond. A mixed plate counts its changes,
        // so it keeps the 1.2 per change for every filament count (the generator lays each flush in whole rows).
        if (semm_flush && filaments_cnt > 2)
            volume *= 2. * double(filaments_cnt - 1) / double(filaments_cnt);
        volume *= purge_factor;
    }

    // The Type1 planner wipes each filament's own prime volume after changing to it, in a block
    // per adhesiveness category. On a two-nozzle printer the leaving filament is also rammed at
    // every nozzle change; the tool order groups filaments by nozzle, so a layer crosses
    // (nozzles used - 1) times, charged here to the longest ramming.
    std::vector<WipeTower::PurgeEstimate> purges;
    if (type1 && filaments_cnt > 1) {
        // Saving purge mode primes 15 mm3 where the Bambu Lab prime rule applies (WipeTower::bambu_prime_volume()).
        const bool    saving_mode = (bbl_printer || hotend_rack) &&
                                 opt_enum("prime_volume_mode", int(PrimeVolumeMode::pvmDefault)) == int(PrimeVolumeMode::pvmSaving);
        std::set<int> nozzles;
        size_t        longest_ramming = 0;
        const ConfigOptionInts filament_map(dual_nozzle ? whole_filament_map(config) : std::vector<int>());
        const auto             nozzle_of = [&filament_map](unsigned int id) { return filament_map.values.empty() ? 1 : filament_map.get_at(id); };
        for (size_t i = 0; i < filaments_cnt; ++i) {
            const unsigned int         id = filament_ids[i];
            WipeTower::PurgeEstimate purge;
            purge.prime_volume      = saving_mode ? 15.f : (bbl_printer || hotend_rack) ? float(float_at("filament_prime_volume", id, prime_volume)) : float(prime_volume);
            const TowerInterface::FilamentKind kind = TowerInterface::filament_kind(config, id);
            purge.category          = WipeTower::adhesiveness_category(int_at("filament_adhesiveness_category", id, 0), kind.type, kind.is_support);
            purge.filament_diameter = float(float_at("filament_diameter", id, 1.75));
            purges.push_back(purge);
            if (dual_nozzle) {
                nozzles.insert(nozzle_of(id));
                if (float_at("filament_change_length", id, 0.) > float_at("filament_change_length", filament_ids[longest_ramming], 0.))
                    longest_ramming = i;
            }
        }
        // Edge (flush_into_prime_tower, tests/design_tower_only_flush.md): the plate tower also purges each change's flush,
        // at most the largest flush into the filament from another one of these filaments, times the multiplier. Flushing
        // into infill / objects / support is not subtracted, so the estimate errs larger; the sliced depth replaces it.
        if (plate_tower && bbl_printer && !hotend_rack && !dual_nozzle && flush_into_prime_tower_active(config)) {
            const auto *matrix_opt = dynamic_cast<const ConfigOptionFloats *>(option_of(config, "flush_volumes_matrix"));
            const auto *mult_opt   = dynamic_cast<const ConfigOptionFloats *>(option_of(config, "flush_multiplier"));
            const auto *mult_f     = dynamic_cast<const ConfigOptionFloat *>(option_of(config, "flush_multiplier"));
            double       scale     = mult_opt != nullptr && !mult_opt->values.empty() ? mult_opt->get_at(0) : mult_f != nullptr ? mult_f->value : 1.;
            // Fast purge mode flushes by flush_multiplier_fast on a printer that supports it (effective_flush_multiplier()).
            if (opt_enum("prime_volume_mode", int(PrimeVolumeMode::pvmDefault)) == int(PrimeVolumeMode::pvmFast) && opt_bool("support_fast_purge_mode"))
                if (const ConfigOptionFloats *fast = floats_of("flush_multiplier_fast"); fast != nullptr && !fast->values.empty())
                    scale = fast->get_at(0);
            const std::vector<float> matrix = matrix_opt != nullptr ? WipeTower2::fold_flush_volumes_matrix(config, matrix_opt->values) :
                                                                      std::vector<float>();
            const size_t n = size_t(std::sqrt(double(matrix.size())) + EPSILON);
            for (size_t j = 0; j < filaments_cnt; ++j) {
                float most = 0.f;
                for (size_t i = 0; i < filaments_cnt; ++i)
                    if (i != j && filament_ids[i] < n && filament_ids[j] < n)
                        most = std::max(most, float(matrix[filament_ids[i] * n + filament_ids[j]] * scale));
                purges[j].prime_volume += most;
            }
        }
        if (nozzles.size() > 1)
            purges[longest_ramming].filament_change_length = float(float_at("filament_change_length", filament_ids[longest_ramming], 0.) * double(nozzles.size() - 1));
        // Bambu Studio 2.9.1 ramming on hotend changes too (review S5): on a hotend_as_extruder printer (H3C) every
        // filament leaves its own hotend once a layer and rams filament_change_length; on a rack extruder of a
        // two-nozzle printer (H2C right) a filament leaving its rack hotend rams filament_change_length_nc.
        // Charged once per filament and layer, which over- rather than under-states the tower.
        for (size_t i = 0; i < filaments_cnt; ++i) {
            const unsigned int id = filament_ids[i];
            if (hotend_rack) {
                purges[i].filament_change_length = float(float_at("filament_change_length", id, 0.));
            } else if (dual_nozzle && rack_counts != nullptr) {
                const int extruder = nozzle_of(id) - 1;
                if (extruder >= 0 && size_t(extruder) < rack_counts->values.size() && rack_counts->values[extruder] > 1)
                    purges[i].filament_change_length += float(float_at("filament_change_length_nc", id, 0.));
            }
        }
        if (mixed_layering)
            for (WipeTower::PurgeEstimate &purge : purges) {
                purge.prime_volume           = float(double(purge.prime_volume) * purge_factor);
                purge.filament_change_length = float(double(purge.filament_change_length) * purge_factor);
            }
    }

    // Edge (Type 2 material blocks, wipe_tower_material_blocks): WipeTower2 bands the tower by adhesiveness category
    // when the filaments (the plate's, or a copy's for its own tower) span two or more of them. Each filament's purge
    // and ram, by category. Not mirrored: Local-Z / mixed colour sublayer changes (they depend on the objects). The
    // tower bands them too (D6) and they can purge a filament more than once per layer, so a band can then be deeper
    // than this estimate, as the unbanded Type 2 estimate does not count them either; the sliced depth replaces the
    // estimate (Print::_make_wipe_tower()). The end-of-print
    // unload rams at most what the last filament rams at a tool change, which its band already holds.
    // Without bands the same rams, with the purge WipeTower2 plans (type2_filaments), size the tower below.
    std::vector<WipeTower::PurgeEstimate>              type2_bands;
    std::vector<WipeTower2::FootprintInput::Filament> type2_filaments;
    if (!type1 && filaments_cnt > 1) {
        const bool   semm         = opt_bool("single_extruder_multi_material");
        const bool   printer_rams = opt_bool("enable_filament_ramming");
        const auto  *ramming_bits = dynamic_cast<const ConfigOptionBools *>(option_of(config, "filament_multitool_ramming"));
        const auto  *ramming_pars = dynamic_cast<const ConfigOptionStrings *>(option_of(config, "filament_ramming_parameters"));
        const double ram_ratio    = opt_float("ramming_line_width_ratio");
        const double extra_flow   = opt_float("wipe_tower_extra_flow") / 100.;
        // SEMM purges the flush matrix (Print::_make_wipe_tower()): at most the largest flush into the filament from
        // another one of these filaments, times the multiplier, never less than its minimal purge.
        std::vector<float> flush_into(filaments_cnt, float(prime_volume));
        if (semm_flush) {
            const auto *matrix_opt = dynamic_cast<const ConfigOptionFloats *>(option_of(config, "flush_volumes_matrix"));
            const auto *mult_opt   = dynamic_cast<const ConfigOptionFloats *>(option_of(config, "flush_multiplier"));
            const auto *mult_f     = dynamic_cast<const ConfigOptionFloat *>(option_of(config, "flush_multiplier"));
            const double scale     = mult_opt != nullptr && !mult_opt->values.empty() ? mult_opt->get_at(0) : mult_f != nullptr ? mult_f->value : 1.;
            const std::vector<float> matrix = matrix_opt != nullptr ? WipeTower2::fold_flush_volumes_matrix(config, matrix_opt->values) :
                                                                      std::vector<float>();
            const size_t n = size_t(std::sqrt(double(matrix.size())) + EPSILON);
            for (size_t j = 0; j < filaments_cnt; ++j) {
                float most = 0.f;
                for (size_t i = 0; i < filaments_cnt; ++i)
                    if (i != j && filament_ids[i] < n && filament_ids[j] < n)
                        most = std::max(most, float(matrix[filament_ids[i] * n + filament_ids[j]] * scale));
                flush_into[j] = std::max(most, float(float_at("filament_minimal_purge_on_wipe_tower", filament_ids[j], 0.)));
            }
        }
        std::set<int> categories;
        for (size_t i = 0; i < filaments_cnt; ++i) {
            const unsigned int                 id   = filament_ids[i];
            const TowerInterface::FilamentKind kind = TowerInterface::filament_kind(config, id);
            WipeTower::PurgeEstimate           purge;
            purge.prime_volume       = flush_into[i];
            purge.category           = WipeTower::adhesiveness_category(int_at("filament_adhesiveness_category", id, 0), kind.type, kind.is_support);
            purge.ramming_line_width = float(nozzle_diameter * 1.25 * (ram_ratio > 0. ? ram_ratio : 1.));
            purge.extra_flow         = float(extra_flow > EPSILON ? extra_flow : 1.);
            float ram_width          = float(ram_ratio); // over the outgoing tool's line width (WipeTower2::set_extruder())
            float ram_step           = 1.f;
            if (semm && ramming_pars != nullptr && !ramming_pars->values.empty()) {
                float              width_pct = 100.f, step_pct = 100.f;
                std::istringstream stream(ramming_pars->get_at(id));
                stream >> width_pct >> step_pct;
                ram_width = width_pct / 100;
                ram_step  = step_pct / 100;
            }
            if (semm) {
                // WipeTower2::set_extruder(): "<width %> <step %> <speed per 0.25 s>...", rammed with the printer's ramming on.
                if (printer_rams && ramming_pars != nullptr && !ramming_pars->values.empty()) {
                    std::istringstream stream(ramming_pars->get_at(id));
                    float              width_pct = 100.f, step_pct = 100.f, speed = 0.f, sum = 0.f;
                    stream >> width_pct >> step_pct;
                    while (stream >> speed)
                        sum += speed;
                    purge.ramming_volume     = 0.25f * sum;
                    purge.ramming_line_width = float(nozzle_diameter * 1.25 * width_pct / 100.);
                    purge.ramming_step       = step_pct / 100.f;
                }
            } else {
                const double ram_volume = float_at("filament_multitool_ramming_volume", id, 0.);
                const bool   rams       = ramming_bits != nullptr && !ramming_bits->values.empty() && ramming_bits->get_at(id) &&
                                  float_at("filament_multitool_ramming_flow", id, 0.) > 0. && ram_volume > 0.;
                purge.ramming_volume    = rams ? float(ram_volume) : 0.f;
            }
            type2_bands.push_back(purge);
            categories.insert(purge.category);

            // Each tool's rows lie at its own nozzle's width (WipeTower2::tool_line_width()).
            WipeTower2::FootprintInput::Filament filament;
            filament.line_width         = float(nozzle_diameter_for_filament(config, id + 1)) * 1.25f; // Width_To_Nozzle_Ratio
            filament.ramming_line_width = filament.line_width * ram_width;
            filament.ramming_volume     = purge.ramming_volume;
            filament.ramming_step       = ram_step;
            filament.has_ramming        = semm ? printer_rams : purge.ramming_volume > 0.f;
            filament.wipe_volume        = std::max(float(prime_volume), float(float_at("filament_minimal_purge_on_wipe_tower", id, 0.)));
            type2_filaments.push_back(filament);
        }
        if (categories.size() < 2 || !opt_bool("wipe_tower_material_blocks"))
            type2_bands.clear();
        if (mixed_layering)
            for (WipeTower::PurgeEstimate &purge : type2_bands) {
                purge.prime_volume   = float(double(purge.prime_volume) * purge_factor);
                purge.ramming_volume = float(double(purge.ramming_volume) * purge_factor);
            }
    }

    // PR-C: on a mixed-diameter rack printer (H3C; the only one the merged tower runs on) the Type 1 tower keeps one block
    // per category and nozzle, each purge at its nozzle's tower width (Bambu Studio 2.9.1's per-diameter table: 0.4 mm lines
    // for a 0.2 nozzle, 0.8 mm for 0.4 / 0.6 / 0.8). The structure width follows the finest nozzle. Every nozzle purges its
    // first tower layer at the first layer's height (Edge never merges layer 0) and a block is as deep as its deepest layer,
    // so the depth is sized at that height, not at the merged slabs above (review #1072 (g)).
    float mixed_structure_width = 0.f;
    if (type1 && hotend_rack && purges.size() > 1) {
        std::vector<double> diameters;
        for (size_t i = 0; i < filaments_cnt; ++i)
            diameters.push_back(nozzle_diameter_for_filament(config, filament_ids[i] + 1));
        const double finest = *std::min_element(diameters.begin(), diameters.end());
        const double widest = *std::max_element(diameters.begin(), diameters.end());
        if (finest > EPSILON && widest > finest + EPSILON) {
            auto per_nozzle_width = [&opt_float](double d) {
                static const double table_d[] = { 0.2, 0.4, 0.6, 0.8 };
                static const double table_w[] = { 0.4, 0.8, 0.8, 0.8 };
                for (size_t k = 0; k < 4; ++k)
                    if (std::abs(d - table_d[k]) < 1e-3)
                        return table_w[k];
                const double preset = opt_float("prime_tower_line_width");
                return preset > 0. ? preset : d * 1.25;
            };
            for (size_t i = 0; i < filaments_cnt; ++i) {
                purges[i].nozzle_diameter = float(diameters[i]);
                purges[i].line_width      = float(per_nozzle_width(diameters[i]));
            }
            mixed_structure_width = float(per_nozzle_width(finest));
        }
    }

    const double min_depth      = WipeTower::get_limit_depth_by_height(float(max_object_height), !type1);
    // Bambu Studio 2.9.1 prime_tower_line_width (Type1 only; 0 = from the nozzle diameter).
    const float  tower_line_width = mixed_structure_width > 0.f ? mixed_structure_width :
                                    type1                       ? float(std::max(0., opt_float("prime_tower_line_width"))) : 0.f;
    const float  perimeter_width = tower_line_width > 0.f ? tower_line_width : float(nozzle_diameter) * 1.25f; // Width_To_Nozzle_Ratio
    // With nothing to purge, plan_tower_new sizes the tower for wrapping detection or the
    // stability minimum; WipeTower2 only knows the latter.
    const double idle_depth = (type1 && wrapping && !smooth_timelapse) ? WipeTower::get_wrapping_detection_depth() : min_depth;
    // A Type2 tower without bands that purges the prime volume: the rows WipeTower2 lays for each tool change, counted by
    // the generator's own planner. The volume spread over the tower's area, which sized it before, leaves out the part
    // of every row the walls and the ramming lines take, the rounding up to whole rows, the ram rows and the structure
    // line the tower adds, so the generated tower reached past its estimate and off the bed. A flush matrix purge
    // (semm_flush) is not known per change before slicing and keeps its volume estimate.
    const bool cyclic  = opt_enum("toolchange_ordering", int(ToolChangeOrderingType::Default)) == int(ToolChangeOrderingType::Cyclic);
    Vec2f      planned = Vec2f::Zero();
    if (type2_bands.empty() && !type2_filaments.empty() && !semm_flush && volume > EPSILON) {
        const double               extra_flow = opt_float("wipe_tower_extra_flow") / 100.;
        WipeTower2::FootprintInput in;
        in.filaments          = type2_filaments;
        // A layer starts with the loaded filament, so it changes one time less than it has filaments; a cyclic order
        // starts every layer with the same one and changes to all of them.
        in.changes            = cyclic ? filaments_cnt : filaments_cnt - 1;
        in.changes_factor     = mixed_layering ? purge_factor : 1.;
        in.width              = float(width);
        in.structure_width    = perimeter_width;
        in.extra_flow         = float(extra_flow > EPSILON ? extra_flow : 1.);
        in.ramming_spacing    = float(extra_spacing);
        in.wipe_spacing       = float(extra_spacing * (extra_flow > EPSILON ? extra_flow : 1.));
        in.first_layer_height = float(first_layer_height);
        in.layer_height       = float(object_layer_height);
        in.height             = float(max_object_height);
        in.rib_wall           = rib_wall;
        in.fillet             = opt_bool("wipe_tower_fillet_wall");
        in.rib_width          = float(rib_width);
        in.extra_rib_length   = float(extra_rib_length);
        planned               = WipeTower2::estimate_footprint(in);
    }
    if (planned.y() > EPSILON && !dual_nozzle) {
        footprint.width = planned.x();
        // A rib wall reaches the stability minimum with its ribs; a body keeps at least that depth reserved.
        footprint.depth = rib_wall ? double(planned.y()) : std::max(min_depth, double(planned.y()));
    } else if (rib_wall) {
        // Both planners square the tower to the purge area and extend the ribs, not the body,
        // below the stability minimum.
        double side;
        if (!type2_bands.empty())
            side = WipeTower::estimate_rib_tower_bbox_side(type2_bands, float(width), float(layer_height), float(nozzle_diameter), float(extra_spacing),
                                                           float(rib_width), float(extra_rib_length), float(max_object_height), 0.f, true);
        else if (!purges.empty())
            side = WipeTower::estimate_rib_tower_bbox_side(purges, float(width), float(layer_height), float(nozzle_diameter), float(extra_spacing), float(rib_width), float(extra_rib_length), float(max_object_height), tower_line_width);
        else {
            // Type2 squares the tower from its purge volume; Type1 with no purge list (a lone
            // filament kept for timelapse or wrapping) sizes for the idle depth.
            const bool   has_purge = !type1 && volume > EPSILON;
            const double square    = has_purge ? std::sqrt(volume / layer_height * extra_spacing) : idle_depth;
            side = WipeTower::rib_footprint_side(float(square), float(square), float(rib_width), float(extra_rib_length), float(max_object_height), !type1);
        }
        footprint.width = footprint.depth = side;
    } else {
        // Mixed layer heights: one row (at the purge row pitch) for each tool change the worst tower layer holds beyond one
        // layer's set, which the generator rounds up on its own. 0 otherwise.
        const double mixed_rows = mixed_layering ? std::ceil((purge_factor - 1.) * double(std::max<size_t>(purge_count, 1)) - 1e-6) *
                                                       double(perimeter_width) * std::max(extra_spacing, 1.) :
                                                   0.;
        double depth;
        if (type1) {
            // plan_tower_new stretches a short purge stack to the stability minimum behind its
            // leading perimeter width.
            depth = purges.empty() ? idle_depth : std::max(min_depth + perimeter_width, double(WipeTower::estimate_tower_blocks_depth(purges, float(width), float(layer_height), float(nozzle_diameter), float(extra_spacing), tower_line_width, float(max_object_height))) + mixed_rows);
        } else if (!type2_bands.empty()) {
            depth = std::max(min_depth, double(WipeTower::estimate_tower_blocks_depth(type2_bands, float(width), float(layer_height),
                                                                                      float(nozzle_diameter), float(extra_spacing), 0.f, -1.f, true)) + mixed_rows);
        } else {
            depth = volume / (layer_height * width);
            // The flush volumes already hold the spacing between wipes.
            if (!semm_flush)
                depth *= extra_spacing;
            depth = std::max(min_depth, depth + mixed_rows);
        }
        footprint.width = width;
        footprint.depth = depth;
    }
    // On two nozzles the volume holds a purge of every filament, one more than a layer usually makes. That room stays,
    // so no tower moves off a place it fits, and the rows count where they need more.
    if (planned.y() > EPSILON && dual_nozzle) {
        footprint.width = std::max(footprint.width, double(planned.x()));
        footprint.depth = std::max(footprint.depth, double(planned.y()));
    }

    footprint.brim_width = opt_float("prime_tower_brim_width");
    if (footprint.brim_width < 0)
        footprint.brim_width = WipeTower::get_auto_brim_by_height(float(max_object_height));
    footprint.brim_width = WipeTower::estimate_brim_real_width(float(footprint.brim_width), float(nozzle_diameter), float(first_layer_height > EPSILON ? first_layer_height : layer_height), !type1, tower_line_width);
    // A tower interface run-in starts outside the tower (wipe_tower_interface_run_in): both
    // generators report its room through the brim width, so the reserved area covers it. Not on a Type 1 tower that
    // uses Bambu Studio's interface features instead (WipeTower: m_interface off); their contact-layer run-in reserves
    // nothing, as in Bambu Studio, and Print::validate() warns about parts in its way.
    const bool bbs_interface = type1 && opt_bool("enable_tower_interface_features") && TowerInterface::bambu_features_supported(config);
    if (!bbs_interface)
        footprint.brim_width = std::max(footprint.brim_width, TowerInterface::run_in_reserve(config, filament_ids, perimeter_width, !type1));
    // Edge: the Bambu Lab tower's nozzle-change run-in starts outside the tower as well, also with the interface
    // features on (WipeTower::reserve_entry_run_in()).
    if (type1)
        footprint.brim_width = std::max(footprint.brim_width, TowerInterface::entry_run_in_reserve(config, filament_ids, perimeter_width));
    // Ribs without the fillet end in square corners, which the brim follows (a tower without the option takes its default, on).
    const ConfigOption *fillet = option_of(config, "wipe_tower_fillet_wall");
    if (rib_wall && fillet != nullptr && !fillet->getBool())
        footprint.brim_width = square_rib_brim_reach(footprint.brim_width);
    return footprint;
}

namespace {

// The print_z of the layers an object prints: its own layer_zs when it has them (and common_height is 0), else the plate's
// first layer and then its layer height (or common_height) up to its top, as generate_object_layers() makes them.
std::vector<double> mixed_layering_object_zs(double first_layer, const MixedLayeringObject &object, double common_height)
{
    if (common_height <= 0. && !object.layer_zs.empty())
        return object.layer_zs;
    std::vector<double> zs;
    const double        height = common_height > 0. ? common_height : object.layer_height;
    const double        top    = object.height;
    if (height < EPSILON || top < EPSILON)
        return zs;
    // A bound on the layers replayed, far above any real object (300 mm at 0.01 mm).
    const size_t max_layers = 30000;
    // The first layer is the plate's when it is set (mixed plates require it: Print's v1 exclusions), else the object's
    // own height (SlicingParameters).
    const double first = first_layer > EPSILON ? first_layer : height;
    zs.emplace_back(first);
    // generate_object_layers(): another layer while its middle stays under the top.
    for (size_t k = 1; k < max_layers && first + (double(k) - 0.5) * height < top; ++k)
        zs.emplace_back(first + double(k) * height);
    return zs;
}

double plate_first_layer(const ConfigBase &config)
{
    const ConfigOption *first_opt = option_of(config, "initial_layer_print_height");
    return first_opt != nullptr ? first_opt->getFloat() : 0.;
}

bool any_object_layer_zs(const std::vector<MixedLayeringObject> &objects)
{
    return std::any_of(objects.begin(), objects.end(), [](const MixedLayeringObject &object) { return !object.layer_zs.empty(); });
}

} // namespace

bool mixed_layering_heights_differ(const std::vector<MixedLayeringObject> &objects)
{
    std::vector<double>              layer_heights;
    std::vector<std::vector<double>> profiles;
    for (const MixedLayeringObject &object : objects)
        layer_heights.emplace_back(object.layer_height);
    if (std::any_of(objects.begin(), objects.end(), [](const MixedLayeringObject &object) { return !object.profile.empty(); }))
        for (const MixedLayeringObject &object : objects)
            profiles.push_back(!object.profile.empty() ? object.profile :
                                                         std::vector<double>{0., object.layer_height, object.height, object.layer_height});
    return mixed_layering_differs(layer_heights, profiles);
}

namespace {

// A layer of the plate: its Z, the filaments of the objects that print a layer there (sorted, unique) and those objects.
struct MixedLayer
{
    double                    z = 0.;
    std::vector<unsigned int> filaments;
    std::vector<int>          objects;
};

// The plate's layers, every object at its own layers (common_height 0) or all at common_height, merged within
// EPSILON as ToolOrdering::initialize_layers() merges them.
std::vector<MixedLayer> mixed_layering_layers(const ConfigBase &config, const std::vector<MixedLayeringObject> &objects, double common_height)
{
    const double first_layer = plate_first_layer(config);
    std::vector<std::pair<double, size_t>> zs;
    for (size_t i = 0; i < objects.size(); ++i)
        for (double z : mixed_layering_object_zs(first_layer, objects[i], common_height))
            zs.emplace_back(z, i);
    std::sort(zs.begin(), zs.end());
    std::vector<MixedLayer> layers;
    for (const auto &[z, i] : zs) {
        if (layers.empty() || z - layers.back().z > EPSILON)
            layers.push_back({z, {}, {}});
        append(layers.back().filaments, objects[i].filaments);
        layers.back().objects.emplace_back(int(i));
    }
    for (MixedLayer &layer : layers) {
        sort_remove_duplicates(layer.filaments);
        sort_remove_duplicates(layer.objects);
    }
    return layers;
}

// Shared tool pass S3: the layers merged into the groups ToolOrdering::plan_shared_pass() makes when every two objects
// may share (mixed_layering_shared_estimate() made sure of that): the same rule (mixed_layering_shared_groups(), the
// first layer alone, T from the same params) and the same "only when it saves a tool change" model. A group becomes one
// layer at its anchor's Z with its members' filaments, as a grouped LayerTools is. Unchanged when grouping saves nothing.
std::vector<MixedLayer> mixed_layering_shared_layers(std::vector<MixedLayer> layers, const MixedLayeringTowerParams &params)
{
    std::vector<MixedLayeringSharedLayer>  shared(layers.size());
    std::vector<std::vector<unsigned int>> filaments;
    filaments.reserve(layers.size());
    for (size_t i = 0; i < layers.size(); ++i) {
        shared[i].z          = layers[i].z;
        shared[i].objects    = layers[i].objects;
        shared[i].groupable  = i > 0;
        shared[i].span_below = params.join_below(layers[i].z);
        filaments.emplace_back(layers[i].filaments);
    }
    const std::vector<size_t> anchors = mixed_layering_shared_groups(shared, [](int, int) { return true; });
    if (! mixed_layering_shared_tool_changes(filaments, anchors).saves())
        return layers;
    std::vector<MixedLayer> out;
    out.reserve(layers.size());
    for (size_t i = 0; i < layers.size(); ++i) {
        if (anchors[i] == i || out.empty()) {
            out.emplace_back(std::move(layers[i]));
            continue;
        }
        // A group is a run of consecutive Zs, so its anchor is the last layer kept.
        append(out.back().filaments, layers[i].filaments);
        append(out.back().objects, layers[i].objects);
        sort_remove_duplicates(out.back().filaments);
        sort_remove_duplicates(out.back().objects);
    }
    return out;
}

struct MixedLayeringReplay
{
    // The depth measure of the tower layers (mixed_layering_depth_measure()): with the params' volumes and categories
    // empty, tool changes per mm of tower layer height in the worst tower layer.
    double worst_load     = 0.;
    // Tool changes on layers that join the tower layer below.
    size_t joined_changes = 0;
};

// ToolOrdering::fill_wipe_tower_partitions()'s tower layers (mixed_layering_tower_ladder()) over `layers`, with the tool
// changes each layer can make, and their depth measure. `params` from mixed_layering_tower_params(), the builder
// ToolOrdering uses: floor and cap from the printer config, T plate-wide or (PR 3) local.
MixedLayeringReplay replay_mixed_layering(const std::vector<MixedLayer> &layers, const MixedLayeringTowerParams &params)
{
    // Every layer that prints gets a tower layer here (the plate's objects all change filament somewhere).
    std::vector<MixedLayeringTowerLayer> tower_layers;
    const std::vector<unsigned int>     *previous = nullptr;
    for (const MixedLayer &layer : layers) {
        if (layer.filaments.empty())
            continue;
        // One change per filament of the layer; one less when the layer before ends on one of them for certain (all of
        // its filaments are among this layer's), as the tool ordering starts a layer with the filament loaded. Which
        // changes they are is not known before slicing: the count only.
        const size_t filaments = layer.filaments.size();
        size_t       changes   = filaments;
        if (previous == nullptr || std::includes(layer.filaments.begin(), layer.filaments.end(), previous->begin(), previous->end()))
            changes = filaments - 1;
        previous = &layer.filaments;
        tower_layers.push_back({layer.z, true, changes, {}});
    }
    const MixedLayeringTowerLadder ladder = mixed_layering_tower_ladder(tower_layers, params);
    MixedLayeringReplay            out;
    out.worst_load     = mixed_layering_depth_measure(tower_layers, ladder, params);
    out.joined_changes = ladder.joined_changes;
    return out;
}

// The finest and the coarsest object layer height.
std::pair<double, double> mixed_layering_heights(const std::vector<MixedLayeringObject> &objects)
{
    double finest = 0., coarsest = 0.;
    for (const MixedLayeringObject &object : objects)
        if (object.layer_height > EPSILON) {
            finest   = finest == 0. ? object.layer_height : std::min(finest, object.layer_height);
            coarsest = std::max(coarsest, object.layer_height);
        }
    return {finest, coarsest};
}

// PR 3: on a plate where an object prints its own layers (a variable layer height profile), the threshold of each layer
// is local, as ToolOrdering takes it from the sliced layers (Print::wipe_tower_mixed_layering_local()). Empty otherwise.
MixedLayeringLocalHeight mixed_layering_local_height(const ConfigBase &config, const std::vector<MixedLayeringObject> &objects)
{
    MixedLayeringLocalHeight local;
    if (!any_object_layer_zs(objects))
        return local;
    const double first_layer = plate_first_layer(config);
    for (const MixedLayeringObject &object : objects)
        local.add_object(0., mixed_layering_object_zs(first_layer, object, 0.));
    return local;
}

MixedLayeringReplay replay_mixed_plate(const ConfigBase &config, const std::vector<MixedLayeringObject> &objects, double finest, double coarsest)
{
    return replay_mixed_layering(mixed_layering_layers(config, objects, 0.),
                                 mixed_layering_tower_params(config, finest, coarsest, mixed_layering_local_height(config, objects)));
}

} // namespace

double mixed_layering_purge_factor(const ConfigBase &config, const std::vector<MixedLayeringObject> &objects, bool shared_pass)
{
    if (!mixed_layering_heights_differ(objects))
        return 1.;
    const auto [finest, coarsest] = mixed_layering_heights(objects);
    if (finest <= EPSILON)
        return 1.;
    MixedLayeringReplay mixed;
    if (shared_pass) {
        // S3: the tower layers of the shared tool pass groups.
        const MixedLayeringTowerParams params = mixed_layering_tower_params(config, finest, coarsest, mixed_layering_local_height(config, objects));
        mixed = replay_mixed_layering(mixed_layering_shared_layers(mixed_layering_layers(config, objects, 0.), params), params);
    } else
        mixed = replay_mixed_plate(config, objects, finest, coarsest);
    // The plate estimate_wipe_tower_footprint() sizes: every object at the finest layer_height (the layer height it is
    // passed). A variable profile's thinner layers then count in the ratio.
    const MixedLayeringReplay reference = replay_mixed_layering(mixed_layering_layers(config, objects, finest),
                                                                mixed_layering_tower_params(config, finest, coarsest));
    if (reference.worst_load <= EPSILON || mixed.worst_load <= reference.worst_load)
        return 1.;
    return mixed.worst_load / reference.worst_load;
}

bool mixed_layering_shared_printer_allows(const ConfigBase &config, bool bambu)
{
    const ConfigOption *semm    = option_of(config, "single_extruder_multi_material");
    const auto         *nozzles = dynamic_cast<const ConfigOptionFloats *>(option_of(config, "nozzle_diameter"));
    const size_t        count   = semm != nullptr && semm->getBool() ? size_t(1) : nozzles != nullptr ? nozzles->values.size() : size_t(1);
    const auto         *model   = dynamic_cast<const ConfigOptionString *>(option_of(config, "printer_model"));
    const auto         *notes   = dynamic_cast<const ConfigOptionString *>(option_of(config, "printer_notes"));
    const std::string   notes_s = notes != nullptr ? notes->value : std::string();
    // The Prusa XL (is_XL_printer()) and the Snapmaker U1 family.
    const bool tool_changer = (model != nullptr && PlateBedTypes::is_snapmaker_u1_model(model->value)) ||
                              (notes_s.find("PRINTER_VENDOR_PRUSA3D") != std::string::npos && notes_s.find("PRINTER_MODEL_XL") != std::string::npos);
    return mixed_layering_shared_printer_ok(count, bambu, tool_changer);
}

bool mixed_layering_shared_estimate(const ConfigBase &config, const std::vector<MixedLayeringObject> &objects, bool bambu,
                                    bool custom_gcode, const Polygon &tower)
{
    const ConfigOption *key = option_of(config, "mixed_layering_shared_pass");
    if (key == nullptr || !key->getBool() || custom_gcode || objects.size() < 2 || !mixed_layering_heights_differ(objects))
        return false;
    // Decision 14.
    const ConfigOption *skirt_loops  = option_of(config, "skirt_loops");
    const ConfigOption *skirt_height = option_of(config, "skirt_height");
    const ConfigOption *draft_shield = option_of(config, "draft_shield");
    if (skirt_loops != nullptr && skirt_loops->getInt() > 0 &&
        ((skirt_height != nullptr && skirt_height->getInt() > 1) || (draft_shield != nullptr && draft_shield->getInt() == int(dsEnabled))))
        return false;
    if (!mixed_layering_shared_printer_allows(config, bambu))
        return false;
    for (const MixedLayeringObject &object : objects)
        if (object.supports || object.hulls.empty())
            return false;
    // The slice's clearance on its sliced outlines, and 1 mm more on the model's (an XY compensation or a part the slice
    // widens must not turn a pair the estimate grouped into one the slice refuses).
    const auto *nozzles = dynamic_cast<const ConfigOptionFloats *>(option_of(config, "nozzle_diameter"));
    double      nozzle  = 0.;
    if (nozzles != nullptr)
        for (const double d : nozzles->values)
            nozzle = std::max(nozzle, d);
    const double clearance = mixed_layering_shared_clearance(nozzle) + 1.;
    for (size_t a = 0; a < objects.size(); ++a)
        for (size_t b = a + 1; b < objects.size(); ++b) {
            std::vector<unsigned int> common;
            std::set_intersection(objects[a].filaments.begin(), objects[a].filaments.end(), objects[b].filaments.begin(),
                                  objects[b].filaments.end(), std::back_inserter(common));
            if (common.empty() || !mixed_layering_hulls_clear(objects[a].hulls, objects[b].hulls, clearance))
                return false;
        }
    if (!tower.empty()) {
        // The slice adds the side scrape's reach (prime_tower_side_scrape_margin()).
        double              scrape  = 0.;
        const ConfigOption *on      = option_of(config, "prime_tower_side_scrape");
        const ConfigOption *gap     = option_of(config, "prime_tower_side_scrape_wall_gap");
        const ConfigOption *length  = option_of(config, "prime_tower_side_scrape_length");
        if (on != nullptr && on->getBool() && gap != nullptr && length != nullptr)
            scrape = std::max(0., gap->getFloat() + length->getFloat());
        for (const MixedLayeringObject &object : objects)
            if (!mixed_layering_hulls_clear(object.hulls, Polygons{tower}, clearance + scrape))
                return false;
    }
    return true;
}

size_t mixed_layering_joined_changes(const ConfigBase &config, const std::vector<MixedLayeringObject> &objects)
{
    if (!mixed_layering_heights_differ(objects))
        return 0;
    const auto [finest, coarsest] = mixed_layering_heights(objects);
    if (finest <= EPSILON)
        return 0;
    return replay_mixed_plate(config, objects, finest, coarsest).joined_changes;
}

Polygon placed_wipe_tower_footprint(const ConfigBase &config, const WipeTowerFootprint &footprint, const Vec2d &pos)
{
    // Print::validate()'s hull: the outline, grown by the brim, rotated about the tower's corner.
    Polygon outline = estimate_wipe_tower_first_layer_outline(config, resolve_wipe_tower_type(config), footprint.width, footprint.depth,
                                                              footprint.height);
    if (footprint.brim_width > EPSILON) {
        Polygons brimmed = offset(outline, float(scale_(footprint.brim_width)));
        if (!brimmed.empty())
            outline = brimmed.front();
    }
    if (const double angle = wipe_tower_rotation_deg(config); std::abs(angle) > EPSILON)
        outline.rotate(angle * PI / 180.);
    outline.translate(Point(scale_(pos.x()), scale_(pos.y())));
    return outline;
}

std::optional<Vec2d> wipe_tower_position_clear_of_exclusion(const ConfigBase         &config,
                                                            const WipeTowerFootprint &footprint,
                                                            const Polygons           &excluded,
                                                            const Vec2d              &bed_size,
                                                            const Vec2d              &preferred,
                                                            const Vec2d              &current)
{
    if (footprint.width < EPSILON || footprint.depth < EPSILON || excluded.empty())
        return std::nullopt;
    auto clear_at = [&](const Vec2d &pos) {
        return intersection(excluded, Polygons{ placed_wipe_tower_footprint(config, footprint, pos) }).empty();
    };
    if (clear_at(current))
        return std::nullopt;

    // The GUI's default clamp keeps the brim WIPE_TOWER_AUTO_MARGIN inside the bed; a Type2 cone
    // bulges past the body box like a brim does (PartPlate::estimate_wipe_tower_polygon).
    const BoundingBox body  = get_extents(estimate_wipe_tower_first_layer_outline(config, resolve_wipe_tower_type(config), footprint.width,
                                                                                   footprint.depth, footprint.height));
    const double      bulge = std::max({ 0., unscale<double>(body.max.x()) - footprint.width, unscale<double>(body.max.y()) - footprint.depth,
                                         -unscale<double>(body.min.x()), -unscale<double>(body.min.y()) });
    auto range = [&](double bed, double size) {
        double lo = WIPE_TOWER_AUTO_MARGIN + footprint.brim_width + bulge, hi = bed - size - lo;
        if (lo > hi) { // a cramped bed: the validity margin instead
            lo = WIPE_TOWER_MARGIN + footprint.brim_width + bulge;
            hi = std::max(lo, bed - size - lo);
        }
        return std::make_pair(lo, hi);
    };
    const auto [x_lo, x_hi] = range(bed_size.x(), footprint.width);
    const auto [y_lo, y_hi] = range(bed_size.y(), footprint.depth);
    const Vec2d candidates[] = {
        { std::clamp(preferred.x(), x_lo, x_hi), std::clamp(preferred.y(), y_lo, y_hi) },
        { x_lo, y_hi }, { x_hi, y_hi }, { x_lo, y_lo }, { x_hi, y_lo },
    };
    for (const Vec2d &candidate : candidates)
        if (clear_at(candidate))
            return candidate;
    return std::nullopt;
}

std::optional<Point> nearest_clear_wipe_tower_anchor(const BoundingBox &anchor_bounds, const Polygon &footprint,
                                                     const Polygons &obstacles, const Point &target)
{
    // The anchors that put the footprint on a convex obstacle form the obstacle grown by the
    // reflected footprint. For two convex shapes that Minkowski sum is the hull of the
    // differences of their vertices.
    const Polygon tower = Geometry::convex_hull(footprint.points);
    Polygons      blocked;
    blocked.reserve(obstacles.size());
    for (const Polygon &obstacle : obstacles) {
        Points differences;
        differences.reserve(obstacle.size() * tower.size());
        for (const Point &o : obstacle.points)
            for (const Point &f : tower.points)
                differences.emplace_back(o - f);
        blocked.emplace_back(Geometry::convex_hull(std::move(differences)));
    }

    // Grown by a hair so bounds pinned to one coordinate on a cramped plate still have an area.
    BoundingBox bounds = anchor_bounds;
    bounds.offset(SCALED_EPSILON);
    const ExPolygons clear = diff_ex(Polygons{ bounds.polygon() }, blocked);

    std::optional<Point> nearest;
    double               nearest_distance = std::numeric_limits<double>::max();
    for (const ExPolygon &region : clear) {
        if (region.contains(target))
            return target;
        for (const Line &edge : to_lines(region)) {
            Point        closest;
            const double distance = edge.distance_to_squared(target, &closest);
            if (distance < nearest_distance) {
                nearest_distance = distance;
                nearest          = closest;
            }
        }
    }
    return nearest;
}

} // namespace Slic3r
