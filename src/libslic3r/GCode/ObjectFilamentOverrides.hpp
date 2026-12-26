// Object filament overrides (tests/design_object_filament_overrides.md, PR 1 to PR 4).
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
//
// PR 3: the part cooling fan (min / max speed, fan-speed layer time) and the auxiliary fans are not slot values
// either. GCode writes an internal tag FAN_TAG with the object's values (-1 = the filament's) before the first
// extrusion of a visit, and the filament's values again before the next extrusion outside such a visit, the wipe
// tower and a tool change. CoolingBuffer keeps the values in force until the next tag, works the layer's fan speeds
// out with them and drops the tag. Nothing is written on a plate where no object sets a fan value.
//
// PR 4: the same tag carries the role fan speeds (overhang, internal bridge, support interface, ironing), the first
// layers' fan ("No cooling for the first", full fan speed layer) and the layer-time slowdown values. The fan values
// replace the filament's inside CoolingBuffer's formula. The slowdown values are read by the parse too: an object
// with its own values is its own slowdown group (an adjustment per filament and value set), so a longer minimum layer
// time slows only its moves, and "slow down off" leaves them to the other objects. Consistent layer time ignores the
// slowdown values (design 7.6). GCode opens a support interface / ironing fan region for an object value even where
// the filament's is -1.
//
// PR 5: the nozzle temperature delta (design 7.2). Print resolves it per filament at the end of apply()
// (Print::resolve_object_temperature_deltas()):
// - every object the filament prints asks for the same delta (case A): the filament's temperatures are changed for the
//   whole plate through the patched config the support interface temperature uses
//   (Print::config_with_interface_temperatures()), so the tower, tool changes, pre-heat, standby and the estimate all
//   see one value and no line is added;
// - print by object, objects with different deltas on one filament (case B): GCode writes the object's temperatures
//   into its config for the object's block (begin_object_temperature_block()) and waits (M109) for the first layer's
//   temperature before the object starts;
// - by layer, objects with different deltas on one filament (case C): ignored (D8), unless the object opts in
//   (obj_temperature_change_in_layers, Developer). Then M104 (no wait) before the visit's first extrusion and the
//   filament's temperature again after it, before the tower, a tool change, the layer 1 -> 2 switch and the end
//   G-code. No waits inside layers (that is PR 7).
// The delta is 0 by default and 0 means the filament's temperatures, so no sentinel is needed: an object at 0 under a
// Process tab value asks for no change.
//
// PR 6: showing what is active. object_filament_override_keys() lists an object's overriding keys (the object list
// badge and its tooltip). At the end of the G-code export one slice notice (PrintStateBase::SlicingObjectFilamentOverrides)
// says which values were not used or were limited, and why (nothing when every override applies): pressure advance on a filament that keeps
// it off, retraction under firmware retraction, slowdown values under consistent layer time, the ignored and the clamped
// temperature deltas, and (D9) auxiliary fan overrides on visits shorter than OBJECT_AUX_FAN_SHORT_VISIT_S on average,
// timed by CoolingBuffer. The notice changes no G-code.
#pragma once

#include "../PrintConfig.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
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
    // PR 3. Not slot values: CoolingBuffer reads them from GCode's FAN_TAG (fan_tag()).
    std::optional<double> fan_min_speed;                // %
    std::optional<double> fan_max_speed;                // %
    std::optional<double> fan_cooling_layer_time;       // s
    std::optional<double> additional_cooling_fan_speed; // %, the auxiliary fan (P2)
    std::optional<double> optional_cooling_fan_speed;   // %, the optional auxiliary fan (P10)
    // PR 4. Also carried by FAN_TAG. The role fans, the first layers' fan, the layer-time slowdown.
    std::optional<double> overhang_fan_speed;                   // %
    // Not in the tag: GCode reads it where it writes the overhang fan regions (and splits paths at them).
    std::optional<int>    overhang_fan_threshold;               // OverhangFanThreshold
    std::optional<double> internal_bridge_fan_speed;            // %
    std::optional<double> support_material_interface_fan_speed; // %
    std::optional<double> ironing_fan_speed;                    // %
    std::optional<double> close_fan_the_first_x_layers;         // layers
    std::optional<double> full_fan_speed_layer;                 // layer
    std::optional<double> slow_down_layer_time;                 // s
    std::optional<double> slow_down_min_speed;                  // mm/s
    std::optional<bool>   dont_slow_down_outer_wall;
    std::optional<bool>   slow_down_for_layer_cooling;
    // PR 5. Not a slot value: Print resolves it per filament (ObjectTemperatureDeltas). Empty = 0, no change.
    std::optional<int>    nozzle_temperature_delta; // degC
    // The case C opt-in. Not an override by itself.
    bool                  temperature_change_in_layers = false;

    // Any value set (the filament selector alone is not an override).
    bool any() const;
    // Any value carried by FAN_TAG set (PR 3 fans, PR 4 role fans, first layers, slowdown).
    bool any_fan() const;
    // Whether the values apply while filament `filament_id` (0-based) prints.
    bool applies_to(unsigned int filament_id) const { return filament <= 0 || unsigned(filament - 1) == filament_id; }
    // PR 5: the delta while filament `filament_id` (0-based) prints, 0 when none applies.
    int temperature_delta_for(unsigned int filament_id) const
    {
        return this->applies_to(filament_id) ? nozzle_temperature_delta.value_or(0) : 0;
    }
};

// PR 5: `base` + `delta`, kept inside the filament's recommended range [low, high] (an unset range, 0 or low > high, is
// not used). The range only stops the change: a base already outside it is never moved the other way. A base of 0 or
// less (no temperature / "the first layer's") stays as it is.
int object_nozzle_temperature(int base, int delta, int low, int high);

// PR 5: the nozzle temperature deltas of a plate, resolved by Print at the end of apply(). Filaments are 0-based.
struct ObjectTemperatureDeltas
{
    enum class Ignored {
        SharedByLayer,        // by layer, the filament also prints objects with another delta (D8)
        InterfaceTemperature, // a support interface temperature is set for the filament: it wins (design 7.2)
        ConsistentLayerTime,  // the in-layer opt-in, refused while consistent layer time is on (design 7.2 / 7.6)
    };
    struct IgnoredEntry
    {
        Ignored     reason;
        int         filament;
        int         delta;
        std::string object;
        bool operator==(const IgnoredEntry &rhs) const
        {
            return reason == rhs.reason && filament == rhs.filament && delta == rhs.delta && object == rhs.object;
        }
    };
    // Case A: filament -> delta for the whole plate.
    std::map<unsigned int, int> plate;
    // Case B: filaments whose temperatures GCode sets per object block (print by object).
    std::set<unsigned int>      by_object;
    // Case C with the opt-in: filaments whose temperature GCode changes inside layers, for the opted-in objects.
    std::set<unsigned int>      in_layers;
    // Deltas not used, for the slice notices (PR 6).
    std::vector<IgnoredEntry>   ignored;

    bool empty() const { return plate.empty() && by_object.empty() && in_layers.empty() && ignored.empty(); }
    bool operator==(const ObjectTemperatureDeltas &rhs) const
    {
        return plate == rhs.plate && by_object == rhs.by_object && in_layers == rhs.in_layers && ignored == rhs.ignored;
    }
    bool operator!=(const ObjectTemperatureDeltas &rhs) const { return !(*this == rhs); }
};

// PR 5: writes the case A deltas into nozzle_temperature and nozzle_temperature_initial_layer of `config` at each
// filament's flow-variant slot, each kept inside the filament's nozzle_temperature_range_low / high.
void apply_object_temperature_deltas(ConfigBase &config, const std::map<unsigned int, int> &plate);

ObjectFilamentOverrideValues resolve_object_filament_overrides(const PrintObjectConfig &config);

// PR 6: the obj_* keys of `config` (an object's own settings, or the Process tab's) that override something, each with
// its serialized value, by key name. A key at its "follow the filament" value is not listed, nor are the
// filament selector (obj_override_filament) and the in-layers opt-in (obj_temperature_change_in_layers), which change
// nothing by themselves. Feeds the object list badge and its tooltip.
std::vector<std::pair<std::string, std::string>> object_filament_override_keys(const ConfigBase &config);

// PR 6: what the slice notice says about the object filament overrides of a plate: only the values that are ignored
// or limited (owner 2026-12-21: no summary when everything applies). Filaments are 0-based.
struct ObjectFilamentOverrideNotices
{
    enum class Kind {
        PressureAdvanceOff,          // the object sets pressure advance, the filament keeps it off (PR 2, D11)
        FirmwareRetraction,          // retraction length / speeds set under firmware retraction (D12)
        SlowdownConsistentLayerTime, // slowdown values set while consistent layer time acts (PR 4, design 7.6)
        TemperatureIgnored,          // ObjectTemperatureDeltas::ignored (PR 5, D8 / design 7.2)
        TemperatureClamped,          // the delta is cut at the filament's recommended range (design 7.2)
        AuxFanShortVisits,           // auxiliary fan overrides on short object visits (D9)
    };
    struct Entry
    {
        Kind        kind;
        std::string object;       // empty for AuxFanShortVisits
        int         filament = -1;
        double      value    = 0.; // PA value, the delta, or the average visit in seconds
        int         got      = 0;  // TemperatureClamped: the change actually made (degC)
        int         reason   = 0;  // TemperatureIgnored: ObjectTemperatureDeltas::Ignored
        // Entries that differ only by their object are merged (a Process-tab value): `object` is then the first one.
        int         objects  = 1;
    };
    // Only what is ignored or limited; a plate whose overrides all apply has none.
    std::vector<Entry>       entries;

    bool   empty() const { return entries.empty(); }
    size_t count(Kind kind) const
    {
        return size_t(std::count_if(entries.begin(), entries.end(), [kind](const Entry &e) { return e.kind == kind; }));
    }
};

// PR 6: below this average (s), an auxiliary fan override on object visits is reported: the fan needs a few seconds to
// change speed (D9: no hysteresis, a notice only).
constexpr double OBJECT_AUX_FAN_SHORT_VISIT_S = 3.;
bool object_aux_fan_visits_too_short(size_t visits, double seconds);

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
    // PR 3: a line "<tag><fan min %> <fan max %> <fan-speed layer time s> <aux fan %> <optional aux fan %>", each -1 for
    // the filament's own value. CoolingBuffer reads and drops it.
    // PR 4 appends "<overhang fan %> <internal bridge fan %> <support interface fan %> <ironing fan %> <no cooling for
    // the first N layers> <full fan speed layer> <slowdown min layer time s> <slowdown min speed mm/s> <don't slow
    // outer walls 0/1> <slow down for layer cooling 0/1>" (FAN_* indices below).
    static constexpr const char *FAN_TAG = ";_OBJ_FAN ";
    // PR 5: "<tag><seconds>" before the M109 of a case B wait (print by object). It stays in the G-code;
    // GCodeProcessor books the seconds as estimate-only time (a M109 adds none by itself).
    static constexpr const char *TEMPERATURE_WAIT_TAG = "; OBJ_TEMPERATURE_WAIT ";
    // PR 5: "<tag><filament> S<temperature>", at the start of each copy of a case B plate for two nozzles: what the filament
    // prints at from here on. It stays in the G-code; the pre-heat of an idle nozzle (PreCoolingInjector) is made to it.
    // On a tool changer with ooze prevention " I<first layer temperature>" follows, for GCodeProcessor's preheat lines.
    static constexpr const char *NOZZLE_TEMPERATURE_TAG = "; OBJ_NOZZLE_TEMPERATURE F";
    enum FanValue : size_t {
        FAN_MIN = 0, FAN_MAX, FAN_LAYER_TIME, FAN_AUX, FAN_OPTIONAL_AUX,
        FAN_OVERHANG, FAN_INTERNAL_BRIDGE, FAN_SUPPORT_INTERFACE, FAN_IRONING, FAN_FIRST_LAYERS, FAN_FULL_SPEED_LAYER,
        FAN_SLOW_DOWN_LAYER_TIME, FAN_SLOW_DOWN_MIN_SPEED, FAN_DONT_SLOW_OUTER_WALL, FAN_SLOW_DOWN_ENABLED,
        FAN_VALUES_COUNT
    };
    static constexpr size_t      FAN_VALUES = FAN_VALUES_COUNT;
    // PR 4: the first slowdown value; the tag's values from here on decide the object's slowdown group.
    static constexpr size_t      FAN_SLOWDOWN_FIRST = FAN_SLOW_DOWN_LAYER_TIME;
    // The tag line for `values` (null or no fan value: every value -1, the filament's), with its newline.
    static std::string fan_tag(const ObjectFilamentOverrideValues *values);
    // The values of a tag line (after FAN_TAG); a missing or bad value reads -1.
    static std::array<float, FAN_VALUES> parse_fan_tag(std::string_view values);

    // Resolve every object of the plate. Calibration plates never take overrides (the temperature /
    // retraction grid swaps the writer's retraction itself).
    void init(const Print &print);
    void clear();

    // Any object of the plate has an override. False = every call below does nothing.
    bool any() const { return !m_objects.empty(); }
    // Some object turns wipe on, so the generator must record wipe paths even when no filament wipes.
    bool turns_wipe_on() const;
    // Some object sets a fan value, so the generator writes the fan tags (PR 3).
    bool sets_fans() const;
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

// PR 6: the notices of `print` that follow from its configuration (everything but D9, which needs the G-code's times).
// `consistent_layer_time_acts`: the mode acts in this export (it then ignores the objects' slowdown values).
// Empty for a plate without overrides and for calibration plates.
ObjectFilamentOverrideNotices collect_object_filament_override_notices(const Print &print, bool consistent_layer_time_acts);
// PR 6: adds the D9 entry when `visits` auxiliary fan override visits took `seconds` in all and that is too short.
void add_object_aux_fan_notice(ObjectFilamentOverrideNotices &notices, size_t visits, double seconds);
// PR 6: the notice text: one line per entry; empty when `notices` is (nothing ignored or limited).
std::string object_filament_override_notice_text(const Print &print, const ObjectFilamentOverrideNotices &notices);

} // namespace Slic3r
