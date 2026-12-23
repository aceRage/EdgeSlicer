// Object filament overrides (tests/design_object_filament_overrides.md, PR 1 and PR 2).
//
// A filament travel value (z-hop, retraction, wipe) set for an object, or for every object on the Process tab.
// The keys are PrintObjectConfig options (obj_*), so the object's resolved config already holds
// Process tab < object. A negative number or "Follow" means the filament's own value (design D1 fallback).
//
// While an object prints, the generator writes its values into the active filament's slot of the
// per-filament vectors, in both config copies (GCode::m_config and GCodeWriter::config). The slot is put
// back when the visit ends, so the wipe tower, tool changes, skirts, the layer change and the end G-code
// always see the filament's own values (D13). The travel to an object is inside its visit, so it uses the
// arriving object's values (D6). With no override on the plate nothing is written at all.
//
// PR 2: the flow cap and pressure advance are not slot values. GCode reads them from active_values(): _extrude caps
// the speed with the object's value (it replaces the filament's, D10), and writes the object's pressure advance
// lazily before the visit's first extrusion and the filament's back when it extrudes outside such a visit, or before
// the tower / a tool change / the end G-code (GCode::object_override_pa_baseline()).
#pragma once

#include "../PrintConfig.hpp"

#include <optional>
#include <unordered_map>

namespace Slic3r {

class Print;
class PrintObject;

// The overrides of one object, resolved from its PrintObjectConfig. An empty value follows the filament.
struct ObjectFilamentOverrideValues
{
    // 0 = every filament that prints the object, n = filament n (1-based) only.
    int filament = 0;

    std::optional<double> z_hop;
    std::optional<int>    z_hop_type; // ZHopType
    std::optional<double> retract_lift_above;
    std::optional<double> retract_lift_below;
    std::optional<double> retraction_length;
    std::optional<double> retraction_speed;
    std::optional<double> deretraction_speed;
    std::optional<double> retraction_minimum_travel;
    std::optional<bool>   wipe;
    std::optional<double> wipe_distance;
    std::optional<double> retract_before_wipe; // percent
    // PR 2. Not slot values: GCode reads them from the active visit (active_values()).
    std::optional<double> max_volumetric_speed; // mm3/s, 0 = no cap
    std::optional<double> pressure_advance;

    // Any value set (the filament selector alone is not an override).
    bool any() const;
    // Whether the values apply while filament `filament_id` (0-based) prints.
    bool applies_to(unsigned int filament_id) const { return filament <= 0 || unsigned(filament - 1) == filament_id; }
};

ObjectFilamentOverrideValues resolve_object_filament_overrides(const PrintObjectConfig &config);

// Write the values into slot `filament_id` of the per-filament vectors. With firmware retraction the
// length and speeds live in the printer and are left alone (design D12). The writer's copy holds only
// the keys GCodeWriter / Extruder read; the generator's copy holds them all.
void apply_object_filament_overrides(const ObjectFilamentOverrideValues &values, unsigned int filament_id,
                                     bool firmware_retraction, GCodeConfig &writer_config);
void apply_object_filament_overrides_to_print_config(const ObjectFilamentOverrideValues &values, unsigned int filament_id,
                                                     bool firmware_retraction, PrintConfig &gcode_config);

// The generator's state: each object's values, and the filament slot saved while an object prints.
class ObjectFilamentOverrides
{
public:
    // PR 2: a line "<tag><mm3/s>" before the extrusions of an object with its own flow cap (-1: the filament's cap
    // again). Written only while a layer-time stage that speeds moves up runs; CoolingBuffer reads it for consistent
    // layer time and drops it, or leaves it to LayerTimeSpeedSmoothingFilter, which reads and drops it.
    static constexpr const char *MAX_VOLUMETRIC_SPEED_TAG = ";_OBJ_MAX_VOLUMETRIC_SPEED ";

    // Resolve every object of the plate. Calibration plates never take overrides (the temperature /
    // retraction grid swaps the writer's retraction itself).
    void init(const Print &print);
    void clear();

    // Any object of the plate has an override. False = every call below does nothing.
    bool any() const { return !m_objects.empty(); }
    // Some object turns wipe on, so the generator must record wipe paths even when no filament wipes.
    bool turns_wipe_on() const;
    // Some object sets a value that decides how far the filament is retracted, or at which Z the head is, when one object
    // follows another (retraction length and threshold, z-hop). On a Bambu printer their label blocks must then leave both
    // as they found them, or a skipped object leaves the next one with its values.
    bool changes_retraction_or_lift() const;
    // The longest retraction `object` asks for while filament `filament_id` prints it, `filament_length` without one.
    double longest_retraction(const PrintObject &object, unsigned int filament_id, double filament_length) const;
    // The resolved values of `object`, or null.
    const ObjectFilamentOverrideValues *find(const PrintObject &object) const;

    // An object visit starts / ends. enter() saves slot `filament_id` of both configs and writes the
    // object's values; leave() puts the slot back. A second enter() first leaves.
    void enter(const PrintObject &object, unsigned int filament_id, PrintConfig &gcode_config, GCodeConfig &writer_config);
    void leave(PrintConfig &gcode_config, GCodeConfig &writer_config);
    bool entered() const { return m_entered; }
    // The values of the object being printed, while a visit for a filament they apply to is open; else null.
    const ObjectFilamentOverrideValues *active_values() const { return m_entered ? m_active : nullptr; }

private:
    // The slot values that enter() changes, saved before it writes.
    struct Saved
    {
        double z_hop                     = 0.;
        int    z_hop_type                = 0;
        double retract_lift_above        = 0.;
        double retract_lift_below        = 0.;
        double retraction_length         = 0.;
        double retraction_speed          = 0.;
        double deretraction_speed        = 0.;
        double retract_before_wipe       = 0.;
        double retraction_minimum_travel = 0.;
        bool   wipe                      = false;
        double wipe_distance             = 0.;
    };
    static Saved save(const PrintConfig &config, unsigned int filament_id);
    static Saved save(const GCodeConfig &config, unsigned int filament_id);
    static void  restore(const Saved &saved, unsigned int filament_id, PrintConfig &config);
    static void  restore(const Saved &saved, unsigned int filament_id, GCodeConfig &config);

    std::unordered_map<const PrintObject *, ObjectFilamentOverrideValues> m_objects;
    bool         m_firmware_retraction = false;
    bool         m_entered             = false;
    const ObjectFilamentOverrideValues *m_active = nullptr;
    unsigned int m_filament            = 0;
    Saved        m_saved_gcode;
    Saved        m_saved_writer;
};

} // namespace Slic3r
