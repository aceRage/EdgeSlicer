// Object filament overrides (tests/design_object_filament_overrides.md, PR 1-5). See the header.
#include "ObjectFilamentOverrides.hpp"

#include "../LocalesUtils.hpp"
#include "../Print.hpp"

#include <algorithm>

namespace Slic3r {

namespace {

std::optional<double> follow_if_negative(double value)
{
    return value >= 0. ? std::optional<double>(value) : std::nullopt;
}

std::optional<bool> follow_switch(FilamentOverrideSwitch value)
{
    switch (value) {
    case FilamentOverrideSwitch::On: return true;
    case FilamentOverrideSwitch::Off: return false;
    default: return std::nullopt;
    }
}

std::optional<int> follow_overhang_threshold(FilamentOverrideOverhangThreshold value)
{
    return value == FilamentOverrideOverhangThreshold::Follow ? std::nullopt : std::optional<int>(int(value) - 1);
}

std::optional<int> follow_z_hop_type(FilamentOverrideZHopType value)
{
    switch (value) {
    case FilamentOverrideZHopType::Auto: return int(ZHopType::zhtAuto);
    case FilamentOverrideZHopType::Normal: return int(ZHopType::zhtNormal);
    case FilamentOverrideZHopType::Slope: return int(ZHopType::zhtSlope);
    case FilamentOverrideZHopType::Spiral: return int(ZHopType::zhtSpiral);
    default: return std::nullopt;
    }
}

// Slot `i` of a per-filament vector. A shorter vector (one value for every filament) reads its first value
// for every slot, so it is first grown with that value: the other filaments read what they read before.
template<class Option, class Value> void set_slot(Option &option, size_t i, const Value &value)
{
    if (option.values.empty())
        return;
    if (i >= option.values.size())
        option.values.resize(i + 1, option.values.front());
    option.values[i] = value;
}

template<class Value> void set_if(std::optional<Value> value, ConfigOptionFloats &option, size_t i)
{
    if (value)
        set_slot(option, i, *value);
}

// The keys GCodeWriter and Extruder read (all of them in GCodeConfig).
void apply_writer_keys(const ObjectFilamentOverrideValues &v, size_t i, bool firmware_retraction, GCodeConfig &c)
{
    set_if(v.z_hop, c.z_hop, i);
    if (v.z_hop_type)
        set_slot(c.z_hop_types, i, *v.z_hop_type);
    set_if(v.retract_lift_above, c.retract_lift_above, i);
    set_if(v.retract_lift_below, c.retract_lift_below, i);
    // D12: with firmware retraction the length and speeds are the printer's (G10 / G11 carry none).
    if (!firmware_retraction) {
        set_if(v.retraction_length, c.retraction_length, i);
        set_if(v.retraction_speed, c.retraction_speed, i);
        set_if(v.deretraction_speed, c.deretraction_speed, i);
    }
    if (v.retract_before_wipe)
        set_slot(c.retract_before_wipe, i, *v.retract_before_wipe);
}

} // namespace

bool ObjectFilamentOverrideValues::any() const
{
    return z_hop || z_hop_type || retract_lift_above || retract_lift_below || retraction_length || retraction_speed ||
           deretraction_speed || retraction_minimum_travel || wipe || wipe_distance || retract_before_wipe ||
           max_volumetric_speed || pressure_advance || nozzle_temperature_delta || this->any_fan();
}

bool ObjectFilamentOverrideValues::any_fan() const
{
    return fan_min_speed || fan_max_speed || fan_cooling_layer_time || additional_cooling_fan_speed || optional_cooling_fan_speed ||
           overhang_fan_speed || overhang_fan_threshold || internal_bridge_fan_speed || support_material_interface_fan_speed || ironing_fan_speed ||
           close_fan_the_first_x_layers || full_fan_speed_layer || slow_down_layer_time || slow_down_min_speed ||
           dont_slow_down_outer_wall || slow_down_for_layer_cooling;
}

std::string ObjectFilamentOverrides::fan_tag(const ObjectFilamentOverrideValues *values)
{
    std::optional<double> fields[FAN_VALUES];
    if (values != nullptr && values->any_fan()) {
        fields[0] = values->fan_min_speed;
        fields[1] = values->fan_max_speed;
        fields[2] = values->fan_cooling_layer_time;
        fields[3] = values->additional_cooling_fan_speed;
        fields[4] = values->optional_cooling_fan_speed;
        // PR 4.
        const auto as_number = [](const std::optional<bool> &b) { return b ? std::optional<double>(*b ? 1. : 0.) : std::nullopt; };
        fields[FAN_OVERHANG]             = values->overhang_fan_speed;
        fields[FAN_INTERNAL_BRIDGE]      = values->internal_bridge_fan_speed;
        fields[FAN_SUPPORT_INTERFACE]    = values->support_material_interface_fan_speed;
        fields[FAN_IRONING]              = values->ironing_fan_speed;
        fields[FAN_FIRST_LAYERS]         = values->close_fan_the_first_x_layers;
        fields[FAN_FULL_SPEED_LAYER]     = values->full_fan_speed_layer;
        fields[FAN_SLOW_DOWN_LAYER_TIME] = values->slow_down_layer_time;
        fields[FAN_SLOW_DOWN_MIN_SPEED]  = values->slow_down_min_speed;
        fields[FAN_DONT_SLOW_OUTER_WALL] = as_number(values->dont_slow_down_outer_wall);
        fields[FAN_SLOW_DOWN_ENABLED]    = as_number(values->slow_down_for_layer_cooling);
    }
    std::string out = FAN_TAG;
    for (size_t i = 0; i < FAN_VALUES; ++i) {
        if (i > 0)
            out += ' ';
        // '.' whatever the locale: CoolingBuffer reads it back with atof_decimal_point.
        out += fields[i] ? float_to_string_decimal_point(*fields[i], 3, false) : std::string("-1");
    }
    out += '\n';
    return out;
}

std::array<float, ObjectFilamentOverrides::FAN_VALUES> ObjectFilamentOverrides::parse_fan_tag(std::string_view values)
{
    std::array<float, FAN_VALUES> out;
    out.fill(-1.f);
    size_t pos = 0;
    for (size_t i = 0; i < FAN_VALUES; ++i) {
        pos = values.find_first_not_of(' ', pos);
        if (pos == std::string_view::npos)
            break;
        const size_t end = std::min(values.find(' ', pos), values.size());
        double       v   = 0.;
        if (try_parse_double_decimal_point(values.substr(pos, end - pos), v) && v >= 0.)
            out[i] = float(v);
        pos = end;
    }
    return out;
}

ObjectFilamentOverrideValues resolve_object_filament_overrides(const PrintObjectConfig &config)
{
    ObjectFilamentOverrideValues v;
    v.filament                  = config.obj_override_filament.value;
    v.z_hop                     = follow_if_negative(config.obj_z_hop.value);
    v.z_hop_type                = follow_z_hop_type(config.obj_z_hop_types.value);
    v.retract_lift_above        = follow_if_negative(config.obj_retract_lift_above.value);
    v.retract_lift_below        = follow_if_negative(config.obj_retract_lift_below.value);
    v.retraction_length         = follow_if_negative(config.obj_retraction_length.value);
    v.retraction_speed          = follow_if_negative(config.obj_retraction_speed.value);
    v.deretraction_speed        = follow_if_negative(config.obj_deretraction_speed.value);
    v.retraction_minimum_travel = follow_if_negative(config.obj_retraction_minimum_travel.value);
    v.wipe                      = follow_switch(config.obj_wipe.value);
    v.wipe_distance             = follow_if_negative(config.obj_wipe_distance.value);
    v.retract_before_wipe       = follow_if_negative(config.obj_retract_before_wipe.value);
    v.max_volumetric_speed      = follow_if_negative(config.obj_filament_max_volumetric_speed.value);
    v.pressure_advance          = follow_if_negative(config.obj_pressure_advance.value);
    v.fan_min_speed                = follow_if_negative(config.obj_fan_min_speed.value);
    v.fan_max_speed                = follow_if_negative(config.obj_fan_max_speed.value);
    v.fan_cooling_layer_time       = follow_if_negative(config.obj_fan_cooling_layer_time.value);
    v.additional_cooling_fan_speed = follow_if_negative(config.obj_additional_cooling_fan_speed.value);
    v.optional_cooling_fan_speed   = follow_if_negative(config.obj_optional_cooling_fan_speed.value);
    v.overhang_fan_speed                   = follow_if_negative(config.obj_overhang_fan_speed.value);
    v.overhang_fan_threshold               = follow_overhang_threshold(config.obj_overhang_fan_threshold.value);
    v.internal_bridge_fan_speed            = follow_if_negative(config.obj_internal_bridge_fan_speed.value);
    v.support_material_interface_fan_speed = follow_if_negative(config.obj_support_material_interface_fan_speed.value);
    v.ironing_fan_speed                    = follow_if_negative(config.obj_ironing_fan_speed.value);
    v.close_fan_the_first_x_layers         = follow_if_negative(config.obj_close_fan_the_first_x_layers.value);
    v.full_fan_speed_layer                 = follow_if_negative(config.obj_full_fan_speed_layer.value);
    v.slow_down_layer_time                 = follow_if_negative(config.obj_slow_down_layer_time.value);
    v.slow_down_min_speed                  = follow_if_negative(config.obj_slow_down_min_speed.value);
    v.dont_slow_down_outer_wall            = follow_switch(config.obj_dont_slow_down_outer_wall.value);
    v.slow_down_for_layer_cooling          = follow_switch(config.obj_slow_down_for_layer_cooling.value);
    // PR 5: 0 is the neutral value (no change).
    if (config.obj_nozzle_temperature_delta.value != 0)
        v.nozzle_temperature_delta = config.obj_nozzle_temperature_delta.value;
    v.temperature_change_in_layers = config.obj_temperature_change_in_layers.value;
    return v;
}

int object_nozzle_temperature(int base, int delta, int low, int high)
{
    if (base <= 0 || delta == 0)
        return base;
    int        out       = base + delta;
    const bool has_range = low > 0 && high > 0 && low <= high;
    if (has_range) {
        if (delta > 0)
            out = std::min(out, std::max(high, base));
        else
            out = std::max(out, std::min(low, base));
    }
    // Never off or negative.
    return std::max(out, 1);
}

void apply_object_temperature_deltas(ConfigBase &config, const std::map<unsigned int, int> &plate)
{
    if (plate.empty())
        return;
    const size_t filaments = flow_variant_filament_count(config);
    const auto  *low_opt   = config.option<ConfigOptionInts>("nozzle_temperature_range_low");
    const auto  *high_opt  = config.option<ConfigOptionInts>("nozzle_temperature_range_high");
    for (const char *key : { "nozzle_temperature", "nozzle_temperature_initial_layer" }) {
        auto *opt = config.option<ConfigOptionInts>(key);
        if (opt == nullptr || opt->values.empty())
            continue;
        // Slots and values first, then the writes (as apply_support_interface_temperatures): a short vector is widened
        // so the other filaments keep reading what they read before.
        std::vector<std::pair<size_t, int>> writes;
        for (const auto &[filament, delta] : plate) {
            if (filament >= filaments)
                continue;
            const size_t slot = get_config_idx(config, ConfigFlowDomain::Filament, filament);
            const int    base = opt->get_at(slot);
            const int    low  = low_opt == nullptr || low_opt->values.empty() ? 0 : low_opt->get_at(filament);
            const int    high = high_opt == nullptr || high_opt->values.empty() ? 0 : high_opt->get_at(filament);
            writes.emplace_back(slot, object_nozzle_temperature(base, delta, low, high));
        }
        for (const auto &[slot, temperature] : writes) {
            if (slot >= opt->values.size())
                opt->values.resize(slot + 1, opt->values.front());
            opt->values[slot] = temperature;
        }
    }
}

void apply_object_filament_overrides(const ObjectFilamentOverrideValues &values, unsigned int filament_id,
                                     bool firmware_retraction, GCodeConfig &writer_config)
{
    if (!values.applies_to(filament_id))
        return;
    apply_writer_keys(values, filament_id, firmware_retraction, writer_config);
}

void apply_object_filament_overrides_to_print_config(const ObjectFilamentOverrideValues &values, unsigned int filament_id,
                                                     bool firmware_retraction, PrintConfig &c)
{
    if (!values.applies_to(filament_id))
        return;
    apply_writer_keys(values, filament_id, firmware_retraction, c);
    set_if(values.retraction_minimum_travel, c.retraction_minimum_travel, filament_id);
    if (values.wipe)
        set_slot(c.wipe, filament_id, (unsigned char) (*values.wipe ? 1 : 0));
    set_if(values.wipe_distance, c.wipe_distance, filament_id);
}

void ObjectFilamentOverrides::clear()
{
    m_objects.clear();
    m_firmware_retraction = false;
    m_entered             = false;
    m_active              = nullptr;
}

void ObjectFilamentOverrides::init(const Print &print)
{
    this->clear();
    if (print.calib_mode() != CalibMode::Calib_None)
        return;
    m_firmware_retraction = print.config().use_firmware_retraction.value;
    for (const PrintObject *object : print.objects()) {
        ObjectFilamentOverrideValues values = resolve_object_filament_overrides(object->config());
        if (values.any())
            m_objects.emplace(object, values);
    }
}

bool ObjectFilamentOverrides::turns_wipe_on() const
{
    for (const auto &entry : m_objects)
        if (entry.second.wipe.value_or(false))
            return true;
    return false;
}

bool ObjectFilamentOverrides::sets_fans() const
{
    for (const auto &entry : m_objects)
        if (entry.second.any_fan())
            return true;
    return false;
}

bool ObjectFilamentOverrides::changes_retraction_or_lift() const
{
    return std::any_of(m_objects.begin(), m_objects.end(), [](const auto &entry) {
        const ObjectFilamentOverrideValues &v = entry.second;
        return v.retraction_length || v.retraction_minimum_travel || v.z_hop || v.retract_lift_above || v.retract_lift_below;
    });
}

double ObjectFilamentOverrides::longest_retraction(const PrintObject &object, unsigned int filament_id, double filament_length) const
{
    const ObjectFilamentOverrideValues *values = this->find(object);
    return values != nullptr && !m_firmware_retraction && values->applies_to(filament_id) && values->retraction_length ?
               std::max(filament_length, *values->retraction_length) :
               filament_length;
}

const ObjectFilamentOverrideValues *ObjectFilamentOverrides::find(const PrintObject &object) const
{
    auto it = m_objects.find(&object);
    return it == m_objects.end() ? nullptr : &it->second;
}

ObjectFilamentOverrides::Saved ObjectFilamentOverrides::save(const GCodeConfig &c, unsigned int i)
{
    Saved s;
    s.z_hop               = c.z_hop.get_at(i);
    s.z_hop_type          = c.z_hop_types.get_at(i);
    s.retract_lift_above  = c.retract_lift_above.get_at(i);
    s.retract_lift_below  = c.retract_lift_below.get_at(i);
    s.retraction_length   = c.retraction_length.get_at(i);
    s.retraction_speed    = c.retraction_speed.get_at(i);
    s.deretraction_speed  = c.deretraction_speed.get_at(i);
    s.retract_before_wipe = c.retract_before_wipe.get_at(i);
    return s;
}

ObjectFilamentOverrides::Saved ObjectFilamentOverrides::save(const PrintConfig &c, unsigned int i)
{
    Saved s                     = save(static_cast<const GCodeConfig &>(c), i);
    s.retraction_minimum_travel = c.retraction_minimum_travel.get_at(i);
    s.wipe                      = c.wipe.get_at(i);
    s.wipe_distance             = c.wipe_distance.get_at(i);
    return s;
}

void ObjectFilamentOverrides::restore(const Saved &s, unsigned int i, GCodeConfig &c)
{
    set_slot(c.z_hop, i, s.z_hop);
    set_slot(c.z_hop_types, i, s.z_hop_type);
    set_slot(c.retract_lift_above, i, s.retract_lift_above);
    set_slot(c.retract_lift_below, i, s.retract_lift_below);
    set_slot(c.retraction_length, i, s.retraction_length);
    set_slot(c.retraction_speed, i, s.retraction_speed);
    set_slot(c.deretraction_speed, i, s.deretraction_speed);
    set_slot(c.retract_before_wipe, i, s.retract_before_wipe);
}

void ObjectFilamentOverrides::restore(const Saved &s, unsigned int i, PrintConfig &c)
{
    restore(s, i, static_cast<GCodeConfig &>(c));
    set_slot(c.retraction_minimum_travel, i, s.retraction_minimum_travel);
    set_slot(c.wipe, i, (unsigned char) (s.wipe ? 1 : 0));
    set_slot(c.wipe_distance, i, s.wipe_distance);
}

void ObjectFilamentOverrides::enter(const PrintObject &object, unsigned int filament_id, PrintConfig &gcode_config,
                                    GCodeConfig &writer_config)
{
    if (m_entered)
        this->leave(gcode_config, writer_config);
    const ObjectFilamentOverrideValues *values = this->find(object);
    if (values == nullptr || !values->applies_to(filament_id))
        return;
    m_saved_gcode  = save(gcode_config, filament_id);
    m_saved_writer = save(writer_config, filament_id);
    m_filament     = filament_id;
    m_entered      = true;
    m_active       = values;
    apply_object_filament_overrides_to_print_config(*values, filament_id, m_firmware_retraction, gcode_config);
    apply_object_filament_overrides(*values, filament_id, m_firmware_retraction, writer_config);
}

void ObjectFilamentOverrides::leave(PrintConfig &gcode_config, GCodeConfig &writer_config)
{
    if (!m_entered)
        return;
    restore(m_saved_gcode, m_filament, gcode_config);
    restore(m_saved_writer, m_filament, writer_config);
    m_entered = false;
    m_active  = nullptr;
}

} // namespace Slic3r
