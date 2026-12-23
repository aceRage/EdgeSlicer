#include <catch2/catch.hpp>

#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/SupportActivity.hpp"

#include <set>
#include <utility>
#include <vector>

using namespace Slic3r;

TEST_CASE("Support activity is off when support, raft, enforcers and stabilizers are off", "[SupportActivity]")
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("enable_support", new ConfigOptionBool(false));
    cfg.set_key_value("raft_layers", new ConfigOptionInt(0));
    cfg.set_key_value("enforce_support_layers", new ConfigOptionInt(0));
    cfg.set_key_value("stabilizer_supports", new ConfigOptionEnum<StabilizerMode>(smOff));

    const SupportActivity a = support_activity_from_config(cfg);
    CHECK_FALSE(a.enable_support);
    CHECK(a.raft_layers == 0);
    CHECK(a.enforce_layers == 0);
    CHECK(a.stabilizers == smOff);
    CHECK(a.fins == sfmOff);
    CHECK(a.fin_walls == sfwOff);
    CHECK_FALSE(a.uses_support_material());
    CHECK_FALSE(a.uses_support_addons());
    CHECK_FALSE(a.uses_support_filament());
    CHECK_FALSE(a.uses_support_interface_filament());
    CHECK_FALSE(a.active());
}

TEST_CASE("Support activity follows missing keys as off", "[SupportActivity]")
{
    const SupportActivity a = support_activity_from_config(DynamicPrintConfig());
    CHECK_FALSE(a.active());
    CHECK_FALSE(a.uses_support_filament());
    CHECK_FALSE(a.uses_support_interface_filament());
}

TEST_CASE("Enable supports consumes support and interface filaments", "[SupportActivity]")
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("enable_support", new ConfigOptionBool(true));

    const SupportActivity a = support_activity_from_config(cfg);
    CHECK(a.uses_support_material());
    CHECK(a.uses_support_filament());
    CHECK(a.uses_support_interface_filament());
    CHECK(a.active());
}

TEST_CASE("Raft layers consume support filaments with supports off", "[SupportActivity]")
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("enable_support", new ConfigOptionBool(false));
    cfg.set_key_value("raft_layers", new ConfigOptionInt(2));

    const SupportActivity a = support_activity_from_config(cfg);
    CHECK(a.uses_support_material());
    CHECK(a.uses_support_filament());
    CHECK(a.uses_support_interface_filament());
    CHECK(a.active());
}

TEST_CASE("Enforce support layers consume support filaments with supports off", "[SupportActivity]")
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("enable_support", new ConfigOptionBool(false));
    cfg.set_key_value("enforce_support_layers", new ConfigOptionInt(3));

    const SupportActivity a = support_activity_from_config(cfg);
    CHECK(a.uses_support_material());
    CHECK(a.uses_support_filament());
    CHECK(a.uses_support_interface_filament());
    CHECK(a.active());
}

TEST_CASE("Stabilizers consume the support filament but not the interface filament", "[SupportActivity]")
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("enable_support", new ConfigOptionBool(false));
    cfg.set_key_value("raft_layers", new ConfigOptionInt(0));
    cfg.set_key_value("enforce_support_layers", new ConfigOptionInt(0));
    cfg.set_key_value("stabilizer_supports", new ConfigOptionEnum<StabilizerMode>(smAuto));

    const SupportActivity a = support_activity_from_config(cfg);
    CHECK_FALSE(a.uses_support_material());
    CHECK(a.uses_support_filament());
    CHECK_FALSE(a.uses_support_interface_filament());
    CHECK(a.active());
}

TEST_CASE("Manual stabilizers also count as support-filament use", "[SupportActivity]")
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("stabilizer_supports", new ConfigOptionEnum<StabilizerMode>(smManual));

    const SupportActivity a = support_activity_from_config(cfg);
    CHECK(a.stabilizers == smManual);
    CHECK(a.uses_support_filament());
    CHECK_FALSE(a.uses_support_interface_filament());
}

TEST_CASE("Object support activity falls back to the global scope", "[SupportActivity]")
{
    SupportActivity global;
    global.enable_support = true;
    global.raft_layers    = 1;
    global.enforce_layers = 2;
    global.stabilizers    = smAuto;
    global.fins           = sfmAuto;
    global.fin_walls      = sfwFull;

    ModelConfig object;
    const SupportActivity a = effective_support_activity(object, global);
    CHECK(a.enable_support);
    CHECK(a.raft_layers == 1);
    CHECK(a.enforce_layers == 2);
    CHECK(a.stabilizers == smAuto);
    CHECK(a.fins == sfmAuto);
    CHECK(a.fin_walls == sfwFull);
    CHECK(a.active());
}

TEST_CASE("A layer range can enable support on its own", "[SupportActivity]")
{
    SupportActivity object;
    object.enable_support = false;

    ModelConfig range;
    range.set_key_value("enable_support", new ConfigOptionBool(true));

    const SupportActivity a = effective_support_activity(range, object);
    CHECK(a.enable_support);
    CHECK(a.uses_support_filament());
    CHECK(a.uses_support_interface_filament());
}

TEST_CASE("A layer range can turn support off without dropping a raft from the object", "[SupportActivity]")
{
    SupportActivity object;
    object.enable_support = true;
    object.raft_layers    = 2;

    ModelConfig range;
    range.set_key_value("enable_support", new ConfigOptionBool(false));

    const SupportActivity a = effective_support_activity(range, object);
    CHECK_FALSE(a.enable_support);
    CHECK(a.raft_layers == 2);
    CHECK(a.uses_support_material());
    CHECK(a.active());
}

TEST_CASE("A leftover support filament override is inert when the scope is inactive", "[SupportActivity]")
{
    SupportActivity global;
    ModelConfig     object;
    object.set_key_value("support_filament", new ConfigOptionInt(2));
    object.set_key_value("support_interface_filament", new ConfigOptionInt(3));

    const SupportActivity a = effective_support_activity(object, global);
    CHECK_FALSE(a.active());
    CHECK_FALSE(a.uses_support_filament());
}

TEST_CASE("Object support_filament override is collected when a height range turns support on", "[SupportActivity]")
{
    SupportActivity global;
    ModelConfig     object;
    object.set_key_value("enable_support", new ConfigOptionBool(false));
    object.set_key_value("support_filament", new ConfigOptionInt(2));
    const SupportActivity object_activity = effective_support_activity(object, global);
    CHECK_FALSE(object_activity.active());

    SECTION("no range: leftover override is not collected") {
        std::vector<std::pair<int, ModelConfig>> ranges;
        CHECK_FALSE(object_or_range_support_active(object_activity, ranges));
        std::set<int> slots;
        collect_support_filament_slots_from_model_config(object, 4,
            object_or_range_support_scope(object_activity, ranges), slots);
        CHECK(slots.empty());
    }

    SECTION("a range turns support on: the object's override slot is collected") {
        ModelConfig range;
        range.set_key_value("enable_support", new ConfigOptionBool(true));
        std::vector<std::pair<int, ModelConfig>> ranges;
        ranges.emplace_back(0, range);
        CHECK(object_or_range_support_active(object_activity, ranges));
        std::set<int> slots;
        collect_support_filament_slots_from_model_config(object, 4,
            object_or_range_support_scope(object_activity, ranges), slots);
        REQUIRE(slots.size() == 1);
        CHECK(slots.count(1) == 1); // 1-based slot 2
    }
}

TEST_CASE("A layer range can disable all support activity inherited from the object", "[SupportActivity]")
{
    SupportActivity object;
    object.enable_support = true;
    object.raft_layers    = 2;
    object.enforce_layers = 1;
    object.stabilizers    = smAuto;
    object.fins           = sfmPainted;
    object.fin_walls      = sfwAuto;

    ModelConfig range;
    range.set_key_value("enable_support", new ConfigOptionBool(false));
    range.set_key_value("raft_layers", new ConfigOptionInt(0));
    range.set_key_value("enforce_support_layers", new ConfigOptionInt(0));
    range.set_key_value("stabilizer_supports", new ConfigOptionEnum<StabilizerMode>(smOff));
    range.set_key_value("support_fins", new ConfigOptionEnum<SupportFinsMode>(sfmOff));
    range.set_key_value("support_fin_walls", new ConfigOptionEnum<SupportFinWallsMode>(sfwOff));

    const SupportActivity a = effective_support_activity(range, object);
    CHECK_FALSE(a.enable_support);
    CHECK(a.raft_layers == 0);
    CHECK(a.enforce_layers == 0);
    CHECK(a.stabilizers == smOff);
    CHECK(a.fins == sfmOff);
    CHECK(a.fin_walls == sfwOff);
    CHECK_FALSE(a.active());
}

// ---------------------------------------------------------------------------
// Support add-ons (stabilizers, support fins, fin walls) - the add-ons main's
// PrintObject::has_support_addons() counts as support-filament use.
// ---------------------------------------------------------------------------

namespace {

// One add-on's mode key with an "on" value; the add-on prints the support
// filament without Enable supports and never the interface filament.
struct AddonCase
{
    const char   *name;
    const char   *key;
    ConfigOption *(*make_on)();
    ConfigOption *(*make_off)();
};

const std::vector<AddonCase> &addon_cases()
{
    static const std::vector<AddonCase> cases = {
        { "stabilizers auto", "stabilizer_supports",
          [] { return (ConfigOption *) new ConfigOptionEnum<StabilizerMode>(smAuto); },
          [] { return (ConfigOption *) new ConfigOptionEnum<StabilizerMode>(smOff); } },
        { "stabilizers manual", "stabilizer_supports",
          [] { return (ConfigOption *) new ConfigOptionEnum<StabilizerMode>(smManual); },
          [] { return (ConfigOption *) new ConfigOptionEnum<StabilizerMode>(smOff); } },
        { "support fins auto", "support_fins",
          [] { return (ConfigOption *) new ConfigOptionEnum<SupportFinsMode>(sfmAuto); },
          [] { return (ConfigOption *) new ConfigOptionEnum<SupportFinsMode>(sfmOff); } },
        { "support fins painted", "support_fins",
          [] { return (ConfigOption *) new ConfigOptionEnum<SupportFinsMode>(sfmPainted); },
          [] { return (ConfigOption *) new ConfigOptionEnum<SupportFinsMode>(sfmOff); } },
        { "fin walls auto", "support_fin_walls",
          [] { return (ConfigOption *) new ConfigOptionEnum<SupportFinWallsMode>(sfwAuto); },
          [] { return (ConfigOption *) new ConfigOptionEnum<SupportFinWallsMode>(sfwOff); } },
        { "fin walls full", "support_fin_walls",
          [] { return (ConfigOption *) new ConfigOptionEnum<SupportFinWallsMode>(sfwFull); },
          [] { return (ConfigOption *) new ConfigOptionEnum<SupportFinWallsMode>(sfwOff); } },
        { "brim fins auto", "brim_fins",
          [] { return (ConfigOption *) new ConfigOptionEnum<BrimFinsMode>(bfmAuto); },
          [] { return (ConfigOption *) new ConfigOptionEnum<BrimFinsMode>(bfmOff); } },
    };
    return cases;
}

// A plate-level config with supports, raft and enforcers off.
DynamicPrintConfig support_off_config()
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("enable_support", new ConfigOptionBool(false));
    cfg.set_key_value("raft_layers", new ConfigOptionInt(0));
    cfg.set_key_value("enforce_support_layers", new ConfigOptionInt(0));
    return cfg;
}

} // namespace

TEST_CASE("Every support add-on at plate level consumes the support filament only", "[SupportActivity]")
{
    for (const AddonCase &c : addon_cases()) {
        INFO(c.name);
        DynamicPrintConfig cfg = support_off_config();
        cfg.set_key_value(c.key, c.make_on());
        const SupportActivity a = support_activity_from_config(cfg);
        CHECK_FALSE(a.uses_support_material());
        CHECK(a.uses_support_addons());
        CHECK(a.uses_support_filament());
        CHECK_FALSE(a.uses_support_interface_filament());
        CHECK(a.active());
    }
}

TEST_CASE("An object override turns a support add-on on over a plate with it off", "[SupportActivity]")
{
    for (const AddonCase &c : addon_cases()) {
        INFO(c.name);
        DynamicPrintConfig plate = support_off_config();
        plate.set_key_value(c.key, c.make_off());
        const SupportActivity global = support_activity_from_config(plate);
        REQUIRE_FALSE(global.active());

        ModelConfig object;
        object.set_key_value(c.key, c.make_on());
        object.set_key_value("support_filament", new ConfigOptionInt(3));
        object.set_key_value("support_interface_filament", new ConfigOptionInt(4));
        const SupportActivity a = effective_support_activity(object, global);
        CHECK(a.uses_support_filament());
        CHECK_FALSE(a.uses_support_interface_filament());
        CHECK(a.active());

        // The object's own support_filament override is collected.
        std::set<int> slots;
        const std::vector<std::pair<int, ModelConfig>> no_ranges;
        collect_support_filament_slots_from_model_config(object, 4, object_or_range_support_scope(a, no_ranges), slots);
        CHECK(slots.count(2) == 1); // 1-based slot 3
        // Add-ons never print the interface filament: its override is not collected.
        CHECK(slots.count(3) == 0);
        CHECK(slots.size() == 1);
    }
}

TEST_CASE("An object override turns a support add-on off under a plate with it on", "[SupportActivity]")
{
    for (const AddonCase &c : addon_cases()) {
        INFO(c.name);
        DynamicPrintConfig plate = support_off_config();
        plate.set_key_value(c.key, c.make_on());
        const SupportActivity global = support_activity_from_config(plate);
        REQUIRE(global.active());

        ModelConfig object;
        object.set_key_value(c.key, c.make_off());
        object.set_key_value("support_filament", new ConfigOptionInt(3));
        const SupportActivity a = effective_support_activity(object, global);
        CHECK_FALSE(a.uses_support_filament());
        CHECK_FALSE(a.active());

        // Its leftover support_filament override is inert.
        std::set<int> slots;
        const std::vector<std::pair<int, ModelConfig>> no_ranges;
        collect_support_filament_slots_from_model_config(object, 4, object_or_range_support_scope(a, no_ranges), slots);
        CHECK(slots.empty());
    }
}

TEST_CASE("An object without an add-on override inherits the plate add-on", "[SupportActivity]")
{
    for (const AddonCase &c : addon_cases()) {
        INFO(c.name);
        DynamicPrintConfig plate = support_off_config();
        plate.set_key_value(c.key, c.make_on());
        const SupportActivity global = support_activity_from_config(plate);

        ModelConfig object; // no support keys: follows the plate
        const SupportActivity a = effective_support_activity(object, global);
        CHECK(a.uses_support_filament());
        CHECK_FALSE(a.uses_support_interface_filament());

        // A height range without the key keeps the object's add-on.
        ModelConfig range;
        const SupportActivity r = effective_support_activity(range, a);
        CHECK(r.uses_support_filament());
        CHECK_FALSE(r.uses_support_interface_filament());
    }
}

TEST_CASE("Fin walls with a raft still use the interface filament through the raft", "[SupportActivity]")
{
    // Main gates fin-wall generation off under a raft (fin_walls_active), but the
    // raft itself prints both support filaments, so the config-level answer holds.
    DynamicPrintConfig cfg = support_off_config();
    cfg.set_key_value("raft_layers", new ConfigOptionInt(2));
    cfg.set_key_value("support_fin_walls", new ConfigOptionEnum<SupportFinWallsMode>(sfwFull));
    const SupportActivity a = support_activity_from_config(cfg);
    CHECK(a.uses_support_material());
    CHECK(a.uses_support_filament());
    CHECK(a.uses_support_interface_filament());
}

TEST_CASE("Rib stabilizers and fin wall cutouts follow their mode keys", "[SupportActivity]")
{
    // Ribs are a stabilizer_column_shape and cutouts a support_fin_walls option:
    // neither prints anything unless its add-on's mode key is on.
    DynamicPrintConfig cfg = support_off_config();
    cfg.set_key_value("stabilizer_column_shape", new ConfigOptionEnum<StabilizerColumnShape>(scsRib));
    cfg.set_key_value("support_fin_wall_cutouts", new ConfigOptionEnum<SupportFinWallCutouts>(sfwcDiamond));
    CHECK_FALSE(support_activity_from_config(cfg).active());

    cfg.set_key_value("stabilizer_supports", new ConfigOptionEnum<StabilizerMode>(smAuto));
    CHECK(support_activity_from_config(cfg).uses_support_filament());
    CHECK_FALSE(support_activity_from_config(cfg).uses_support_interface_filament());
}

TEST_CASE("SupportActivity matches PrintObject support predicates for every mode value", "[SupportActivity]")
{
    for (const char *key : support_activity_keys())
        CHECK(print_config_def.get(key) != nullptr);

    for (const auto &stab : ConfigOptionEnum<StabilizerMode>::get_enum_values())
        for (const auto &fins : ConfigOptionEnum<SupportFinsMode>::get_enum_values())
            for (const auto &walls : ConfigOptionEnum<SupportFinWallsMode>::get_enum_values())
              for (const auto &brim_fins : ConfigOptionEnum<BrimFinsMode>::get_enum_values())
                for (int material = 0; material < 4; ++material) {
                    PrintObjectConfig poc;
                    poc.brim_fins.value              = BrimFinsMode(brim_fins.second);
                    poc.stabilizer_supports.value    = StabilizerMode(stab.second);
                    poc.support_fins.value           = SupportFinsMode(fins.second);
                    poc.support_fin_walls.value      = SupportFinWallsMode(walls.second);
                    poc.enable_support.value         = material == 1;
                    poc.raft_layers.value            = material == 2 ? 1 : 0;
                    poc.enforce_support_layers.value = material == 3 ? 2 : 0;

                    DynamicPrintConfig cfg;
                    cfg.apply(poc, true);
                    const SupportActivity a = support_activity_from_config(cfg);

                    INFO(stab.first << " / " << fins.first << " / " << walls.first << " / " << brim_fins.first << " / material " << material);
                    CHECK(a.uses_support_material() == PrintObject::has_support_material(poc));
                    CHECK(a.uses_support_addons() == PrintObject::has_support_addons(poc));
                    CHECK(a.uses_support_filament() ==
                          (PrintObject::has_support_material(poc) || PrintObject::has_support_addons(poc)));
                    CHECK(a.uses_support_interface_filament() == PrintObject::has_support_material(poc));
                }
}

TEST_CASE("Support interface override is collected only where the interface filament prints", "[SupportActivity]")
{
    ModelConfig object;
    object.set_key_value("support_filament", new ConfigOptionInt(2));
    object.set_key_value("support_interface_filament", new ConfigOptionInt(3));
    const std::vector<std::pair<int, ModelConfig>> no_ranges;

    SECTION("supports on: both overrides are collected") {
        SupportActivity a;
        a.enable_support = true;
        std::set<int> slots;
        collect_support_filament_slots_from_model_config(object, 4, object_or_range_support_scope(a, no_ranges), slots);
        CHECK(slots == std::set<int>{ 1, 2 });
    }

    SECTION("fins only, a height range turns supports on: the range adds the interface override") {
        SupportActivity a;
        a.fins = sfmAuto;
        ModelConfig range;
        range.set_key_value("enable_support", new ConfigOptionBool(true));
        std::vector<std::pair<int, ModelConfig>> ranges;
        ranges.emplace_back(0, range);
        const SupportSlotScope scope = object_or_range_support_scope(a, ranges);
        CHECK(scope.support_filament);
        CHECK(scope.support_interface_filament);
        std::set<int> slots;
        collect_support_filament_slots_from_model_config(object, 4, scope, slots);
        CHECK(slots == std::set<int>{ 1, 2 });
    }

    SECTION("fin walls only: just the support filament override") {
        SupportActivity a;
        a.fin_walls = sfwAuto;
        std::set<int> slots;
        collect_support_filament_slots_from_model_config(object, 4, object_or_range_support_scope(a, no_ranges), slots);
        CHECK(slots == std::set<int>{ 1 });
    }
}
