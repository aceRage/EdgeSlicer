#pragma once

#include "PrintConfig.hpp"

#include <set>
#include <utility>
#include <vector>

namespace Slic3r {

/// Effective support activity of one config scope, for the Plater's per-plate
/// pre-slice checks (temperature mixing, flow ratio, cold plate).
///
/// enable_support, raft_layers and enforce_support_layers all make the print
/// consume the support filaments. enforce_support_layers generates support for
/// the first N layers even when normal support is disabled (see its PrintConfig
/// definition), so it is part of the activity check or the per-plate gates
/// could miss a real support filament usage.
///
/// Edge also prints the support filament, never the interface filament, for its
/// support add-ons without Enable supports: side stabilizers (rib stabilizers
/// included, a stabilizer_column_shape), support fins and overhang fin walls
/// (Auto or Full, any cutouts) and brim fins. This mirrors the config-level predicates in
/// Print.hpp: uses_support_material() is PrintObject::has_support_material(),
/// uses_support_addons() is PrintObject::has_support_addons() and
/// uses_support_filament() is PrintObject::uses_support_filament(). A parity
/// case in tests/libslic3r/test_support_activity.cpp checks every mode value
/// against those statics; a new add-on in has_support_addons() must be added
/// here too (field, both resolvers and support_activity_keys()).
struct SupportActivity
{
    bool                enable_support = false;
    int                 raft_layers    = 0;
    int                 enforce_layers = 0;
    StabilizerMode      stabilizers    = smOff;
    SupportFinsMode     fins           = sfmOff;
    SupportFinWallsMode fin_walls      = sfwOff;
    BrimFinsMode        brim_fins      = bfmOff;

    bool uses_support_material() const { return enable_support || raft_layers > 0 || enforce_layers > 0; }
    bool uses_support_addons() const { return stabilizers != smOff || fins != sfmOff || fin_walls != sfwOff || brim_fins != bfmOff; }
    bool uses_support_filament() const { return uses_support_material() || uses_support_addons(); }
    bool uses_support_interface_filament() const { return uses_support_material(); }
    // Object / range leftover support_* keys count when this scope actually
    // consumes the support filament (supports, raft, enforcers or an add-on).
    bool active() const { return uses_support_filament(); }
};

/// The config keys SupportActivity reads, in one place for callers and tests.
inline const std::vector<const char*>& support_activity_keys()
{
    static const std::vector<const char*> keys = { "enable_support", "raft_layers", "enforce_support_layers",
                                                   "stabilizer_supports", "support_fins", "support_fin_walls", "brim_fins" };
    return keys;
}

/// Global support activity from a canonical merged config (defaults when a key is absent).
inline SupportActivity support_activity_from_config(const DynamicPrintConfig &cfg)
{
    SupportActivity out;
    if (cfg.has("enable_support"))
        out.enable_support = cfg.opt_bool("enable_support");
    if (cfg.has("raft_layers"))
        out.raft_layers = cfg.opt_int("raft_layers");
    if (cfg.has("enforce_support_layers"))
        out.enforce_layers = cfg.opt_int("enforce_support_layers");
    if (cfg.has("stabilizer_supports"))
        out.stabilizers = cfg.opt_enum<StabilizerMode>("stabilizer_supports");
    if (cfg.has("support_fins"))
        out.fins = cfg.opt_enum<SupportFinsMode>("support_fins");
    if (cfg.has("support_fin_walls"))
        out.fin_walls = cfg.opt_enum<SupportFinWallsMode>("support_fin_walls");
    if (cfg.has("brim_fins"))
        out.brim_fins = cfg.opt_enum<BrimFinsMode>("brim_fins");
    return out;
}

/// Resolve one scope's support activity; keys absent from the scope fall back
/// to the enclosing scope's values (layer range -> object -> global), so a
/// range that enables support on its own is honored.
inline SupportActivity effective_support_activity(const ModelConfig &config, const SupportActivity &fallback)
{
    SupportActivity out;
    out.enable_support = config.has("enable_support") ?
        config.get().opt_bool("enable_support") : fallback.enable_support;
    out.raft_layers = config.has("raft_layers") ?
        config.get().opt_int("raft_layers") : fallback.raft_layers;
    out.enforce_layers = config.has("enforce_support_layers") ?
        config.get().opt_int("enforce_support_layers") : fallback.enforce_layers;
    out.stabilizers = config.has("stabilizer_supports") ?
        config.get().opt_enum<StabilizerMode>("stabilizer_supports") : fallback.stabilizers;
    out.fins = config.has("support_fins") ?
        config.get().opt_enum<SupportFinsMode>("support_fins") : fallback.fins;
    out.fin_walls = config.has("support_fin_walls") ?
        config.get().opt_enum<SupportFinWallsMode>("support_fin_walls") : fallback.fin_walls;
    out.brim_fins = config.has("brim_fins") ?
        config.get().opt_enum<BrimFinsMode>("brim_fins") : fallback.brim_fins;
    return out;
}

/// Which leftover support keys of one scope are read: support_filament when the
/// scope prints the support filament, support_interface_filament only when it
/// prints the interface filament (support / raft / enforcers, never add-ons alone).
struct SupportSlotScope
{
    bool support_filament           = false;
    bool support_interface_filament = false;
};

inline SupportSlotScope support_slot_scope(const SupportActivity &activity)
{
    return { activity.uses_support_filament(), activity.uses_support_interface_filament() };
}

/// The object's support-key scope, widened by its height ranges: a range that
/// turns support on still uses the object's support filaments, not the global
/// ones. RangeMap entries must expose `.second` as a ModelConfig (layer_config_ranges).
template<typename RangeMap>
inline SupportSlotScope object_or_range_support_scope(const SupportActivity &object_activity, const RangeMap &ranges)
{
    SupportSlotScope out = support_slot_scope(object_activity);
    for (const auto &layer_range : ranges) {
        const SupportSlotScope range = support_slot_scope(effective_support_activity(layer_range.second, object_activity));
        out.support_filament           = out.support_filament || range.support_filament;
        out.support_interface_filament = out.support_interface_filament || range.support_interface_filament;
    }
    return out;
}

/// True when the object or any of its height ranges prints the support filament.
template<typename RangeMap>
inline bool object_or_range_support_active(const SupportActivity &object_activity, const RangeMap &ranges)
{
    return object_or_range_support_scope(object_activity, ranges).support_filament;
}

/// Insert the 0-based support_filament / support_interface_filament slots of one
/// ModelConfig that the scope reads.
inline void collect_support_filament_slots_from_model_config(
    const ModelConfig &config, int num_filaments, const SupportSlotScope &scope, std::set<int> &used_slots_0_based)
{
    const std::pair<const char *, bool> keys[2] = { { "support_filament", scope.support_filament },
                                                    { "support_interface_filament", scope.support_interface_filament } };
    for (const auto &[key, collect] : keys) {
        if (collect && config.has(key)) {
            const int val = config.opt_int(key);
            if (val >= 1 && val <= num_filaments)
                used_slots_0_based.insert(val - 1);
        }
    }
}

} // namespace Slic3r
