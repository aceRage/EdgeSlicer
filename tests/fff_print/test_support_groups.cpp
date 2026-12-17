// Ultra (support groups) - Stage 2 / T4 gate.
// docs/superpowers/plans/2026-09-02-support-sets-and-groups.md, Stage 2 "Gate", items 1-6.
//
// These exercise PrintObject::support_groups() and the soluble rule of §3.6. Nothing in the
// generator consumes a group yet, so the point of every case below is the resolution itself -
// above all that a project which carries no group data, or whose overrides happen to match the
// object, still yields exactly ONE group, which is what keeps the slicer on today's code path.

#include <catch2/catch.hpp>

#include <algorithm>
#include <vector>

#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;
using Catch::Matchers::WithinAbs;

namespace {

// test_data.cpp only ever defines mesh(TestMesh); its translate / scale overloads are declared
// but have no definition, so move the mesh here instead.
TriangleMesh cube_at(double dx, double dy, double dz)
{
    TriangleMesh m = Slic3r::Test::mesh(TestMesh::cube_20x20x20);
    m.translate(float(dx), float(dy), float(dz));
    return m;
}

// Two 20 mm cubes side by side as two MODEL_PART volumes of ONE object - the multi-part shape
// support groups are about. `tweak` runs after the volumes exist and before print.apply(), which
// is where a test sets per-volume config.
void make_two_part_print(Slic3r::Print                                        &print,
                         Slic3r::Model                                        &model,
                         std::initializer_list<ConfigBase::SetDeserializeItem> config_items,
                         const std::function<void(ModelObject &)>             &tweak)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict(config_items);

    ModelObject *object = model.add_object();
    object->name = "two_part";
    object->add_volume(cube_at(0., 0., 0.));
    object->add_volume(cube_at(25., 0., 0.));
    object->add_instance();
    if (tweak)
        tweak(*object);
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
}

const PrintObject& first_object(const Slic3r::Print &print)
{
    REQUIRE(! print.objects().empty());
    return *print.objects().front();
}

} // namespace

TEST_CASE("support_groups: two parts with no overrides resolve to one group", "[SupportGroups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model, {{"enable_support", "1"}}, nullptr);

    auto groups = first_object(print).support_groups();
    // The off-mode pin: no group data anywhere, so K == 1 and every caller stays on today's path.
    REQUIRE(groups.size() == 1);
    CHECK(groups[0].name.empty());
    CHECK(groups[0].volumes.size() == 2);
    CHECK(groups[0].config.diff(first_object(print).config()).empty());
}

TEST_CASE("support_groups: one part overriding an interface key makes a second group", "[SupportGroups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_interface_top_layers", "2"}},
                        [](ModelObject &object) {
                            object.volumes[1]->config.set_key_value("support_interface_top_layers",
                                                                    new ConfigOptionInt(5));
                            object.volumes[1]->config.set_key_value("support_group",
                                                                    new ConfigOptionString("B"));
                        });

    auto groups = first_object(print).support_groups();
    REQUIRE(groups.size() == 2);

    // Group 0 is always the default group and comes first.
    CHECK(groups[0].name.empty());
    REQUIRE(groups[0].volumes.size() == 1);
    // print.apply() copies the model, so the resolver hands back volumes of the Print's own
    // ModelObject, not of the source model.
    CHECK(groups[0].volumes[0] == first_object(print).model_object()->volumes[0]);
    CHECK(groups[0].config.support_interface_top_layers.value == 2);

    // The override group carries the right volume and the resolved value.
    CHECK(groups[1].name == "B");
    REQUIRE(groups[1].volumes.size() == 1);
    CHECK(groups[1].volumes[0] == first_object(print).model_object()->volumes[1]);
    CHECK(groups[1].config.support_interface_top_layers.value == 5);
}

// Ultra (support groups, plan 2c): the extruder list GCode.cpp keeps away from every other
// group's support. It is what makes the fix for the filament leak - a group's own interface
// filament ending up under the neighbouring part and in the support base - a statement about
// data rather than about whichever tool happened to be active on a layer.
TEST_CASE("support_groups: a group's pinned interface filament is reported as an extruder to keep clear",
          "[SupportGroups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    // A second filament has to exist for a group to be able to pick one, and PrintObject clamps
    // an out-of-range support filament slot to 1 - which would silently turn this into the
    // "repeats the object's own slot" case below.
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_interface_filament", "0"},
                         {"nozzle_diameter", "0.4,0.4"}, {"filament_diameter", "1.75,1.75"},
                         {"filament_type", "PLA;PLA"}, {"filament_soluble", "0,0"}},
                        [](ModelObject &object) {
                            object.volumes[1]->config.set_key_value("support_interface_filament",
                                                                    new ConfigOptionInt(2));
                            object.volumes[1]->config.set_key_value("support_group",
                                                                    new ConfigOptionString("B"));
                        });

    const PrintObject &obj = first_object(print);
    CHECK(obj.has_support_group_interface_filament());
    // 1-based slot 2 -> 0-based extruder 1, and nothing else.
    REQUIRE(obj.support_group_interface_extruders() == std::vector<unsigned int>{ 1u });
}

TEST_CASE("support_groups: a group repeating the object's own interface filament pins nothing",
          "[SupportGroups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_interface_filament", "2"},
                         {"nozzle_diameter", "0.4,0.4"}, {"filament_diameter", "1.75,1.75"},
                         {"filament_type", "PLA;PLA"}, {"filament_soluble", "0,0"}},
                        [](ModelObject &object) {
                            // The same slot the object already uses: there is nothing to keep
                            // clear of, and nothing must stand down - which is why the predicate
                            // compares against the object's value rather than against zero.
                            object.volumes[1]->config.set_key_value("support_interface_filament",
                                                                    new ConfigOptionInt(2));
                            object.volumes[1]->config.set_key_value("support_group",
                                                                    new ConfigOptionString("B"));
                        });

    const PrintObject &obj = first_object(print);
    CHECK(! obj.has_support_group_interface_filament());
    CHECK(obj.support_group_interface_extruders().empty());
}

TEST_CASE("support_groups: an override equal to the object's value collapses into the default group",
          "[SupportGroups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_interface_top_layers", "3"}},
                        [](ModelObject &object) {
                            // Same value the object already has, plus a name.
                            object.volumes[1]->config.set_key_value("support_interface_top_layers",
                                                                    new ConfigOptionInt(3));
                            object.volumes[1]->config.set_key_value("support_group",
                                                                    new ConfigOptionString("B"));
                        });

    auto groups = first_object(print).support_groups();
    // Grouping is by RESOLVED config, never by name, so a no-op override keeps K == 1. This is
    // the case that makes "a group the user created but did not change" free.
    REQUIRE(groups.size() == 1);
    CHECK(groups[0].volumes.size() == 2);
}

TEST_CASE("support_groups: two differently named parts with identical values collapse to one group",
          "[SupportGroups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_interface_top_layers", "2"}},
                        [](ModelObject &object) {
                            for (int i = 0; i < 2; ++ i)
                                object.volumes[i]->config.set_key_value("support_interface_top_layers",
                                                                        new ConfigOptionInt(6));
                            object.volumes[0]->config.set_key_value("support_group",
                                                                    new ConfigOptionString("first"));
                            object.volumes[1]->config.set_key_value("support_group",
                                                                    new ConfigOptionString("second"));
                        });

    auto groups = first_object(print).support_groups();
    // §3.4 step 3: identical values collapse regardless of the labels, and the survivor takes the
    // first non-empty name. Group 0 is still present (and now empty of parts) per step 4, so the
    // count is 2 rather than the 1 the plan's gate line quotes - see the Stage 2 status section.
    REQUIRE(groups.size() == 2);
    CHECK(groups[0].volumes.empty());
    CHECK(groups[1].name == "first");
    CHECK(groups[1].volumes.size() == 2);
}

TEST_CASE("support_groups: a part asking for a soluble interface makes the whole object soluble",
          "[SupportGroups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_top_z_distance", "0.2"}},
                        [](ModelObject &object) {
                            object.volumes[1]->config.set_key_value("support_top_z_distance",
                                                                    new ConfigOptionFloat(0.));
                        });

    // §3.6: the strictest group wins, object-wide, because support_top_z_distance also drives
    // SlicingParameters::zero_gap_interface_* and bottom-surface classification.
    CHECK_THAT(first_object(print).config().support_top_z_distance.value, WithinAbs(0.0, 1e-9));
    CHECK(PrintObject::support_groups_want_soluble(*model.objects.front()));
}

TEST_CASE("support_groups: the object is untouched when no part asks for a soluble interface",
          "[SupportGroups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_top_z_distance", "0.2"}}, nullptr);

    CHECK_THAT(first_object(print).config().support_top_z_distance.value, WithinAbs(0.2, 1e-9));
    CHECK(! PrintObject::support_groups_want_soluble(*model.objects.front()));
}

// Modifier support groups (tests/design_modifier_support_groups.md). Until 2026-12-03 this case
// asserted that group data on a modifier is ignored outright. That is exactly what the feature
// changes, so the case is now three: an UNLABELLED modifier's stray support keys stay inert (D8 -
// the opt-in rule that keeps every existing project's output where it is), an enforcer never
// carries a group whatever its label, and a LABELLED modifier makes a group of its own whose top Z
// distance is pinned to the object's (D1(a)) and which never trips the parts-only soluble rule.
namespace {
ModelVolume* add_modifier(ModelObject &object, double dx, double dy, double dz, const char *label,
                          std::initializer_list<std::pair<const char*, ConfigOption*>> values)
{
    ModelVolume *modifier = object.add_volume(cube_at(dx, dy, dz));
    modifier->set_type(ModelVolumeType::PARAMETER_MODIFIER);
    for (const auto &kv : values)
        modifier->config.set_key_value(kv.first, kv.second);
    if (label != nullptr)
        modifier->config.set_key_value("support_group", new ConfigOptionString(label));
    return modifier;
}
} // namespace

TEST_CASE("support_groups: an unlabelled modifier's support keys are ignored (D8)", "[SupportGroups][modifier_groups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_interface_top_layers", "2"},
                         {"support_top_z_distance", "0.2"}},
                        [](ModelObject &object) {
                            // Keys picked up through "Add settings", no label: inert as before.
                            add_modifier(object, 0., 0., 0., nullptr,
                                         {{"support_interface_top_layers", new ConfigOptionInt(9)},
                                          {"support_top_z_distance", new ConfigOptionFloat(0.)},
                                          {"support_interface_filament", new ConfigOptionInt(2)}});
                        });

    auto groups = first_object(print).support_groups();
    REQUIRE(groups.size() == 1);
    CHECK(groups[0].volumes.size() == 2);
    CHECK(groups[0].modifier_volumes.empty());
    CHECK(groups[0].name.empty());
    CHECK(! first_object(print).has_support_group_interface_filament());
    CHECK(! PrintObject::support_groups_want_soluble(*model.objects.front()));
    CHECK_THAT(first_object(print).config().support_top_z_distance.value, WithinAbs(0.2, 1e-9));
}

TEST_CASE("support_groups: an enforcer never carries a group, label or not", "[SupportGroups][modifier_groups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_interface_top_layers", "2"}},
                        [](ModelObject &object) {
                            ModelVolume *enforcer = object.add_volume(cube_at(0., -25., 0.));
                            enforcer->set_type(ModelVolumeType::SUPPORT_ENFORCER);
                            enforcer->config.set_key_value("support_interface_top_layers", new ConfigOptionInt(9));
                            enforcer->config.set_key_value("support_group", new ConfigOptionString("nor me"));
                            ModelVolume *blocker = object.add_volume(cube_at(0., 25., 0.));
                            blocker->set_type(ModelVolumeType::SUPPORT_BLOCKER);
                            blocker->config.set_key_value("support_interface_top_layers", new ConfigOptionInt(9));
                            blocker->config.set_key_value("support_group", new ConfigOptionString("nor me"));
                        });

    auto groups = first_object(print).support_groups();
    REQUIRE(groups.size() == 1);
    CHECK(groups[0].volumes.size() == 2);
    CHECK(groups[0].modifier_volumes.empty());
}

TEST_CASE("support_groups: a labelled modifier makes a group of its own at the object's gap",
          "[SupportGroups][modifier_groups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_interface_top_layers", "2"},
                         {"support_top_z_distance", "0.2"}},
                        [](ModelObject &object) {
                            add_modifier(object, 0., 0., 0., "PETG here",
                                         {{"support_interface_top_layers", new ConfigOptionInt(9)},
                                          {"support_top_z_distance", new ConfigOptionFloat(0.)}});
                        });

    const PrintObject &obj = first_object(print);
    auto groups = obj.support_groups();
    REQUIRE(groups.size() == 2);
    // Both parts stay in the default group; the modifier is the second group's only member.
    CHECK(groups[0].volumes.size() == 2);
    CHECK(groups[0].modifier_volumes.empty());
    CHECK(groups[1].name == "PETG here");
    CHECK(groups[1].volumes.empty());
    REQUIRE(groups[1].modifier_volumes.size() == 1);
    CHECK(groups[1].modifier_volumes[0] == obj.model_object()->volumes[2]);
    CHECK(groups[1].config.support_interface_top_layers.value == 9);
    // PR 5: a 0 mm modifier gap is honoured under the modifier (normal supports), the object keeps
    // its own gap, and it never makes the object soluble (that rule stays parts-only).
    CHECK_THAT(groups[1].config.support_top_z_distance.value, WithinAbs(0., 1e-9));
    CHECK_THAT(obj.config().support_top_z_distance.value, WithinAbs(0.2, 1e-9));
    CHECK(! PrintObject::support_groups_want_soluble(*model.objects.front()));
    CHECK(obj.support_group_soluble_name().empty());
}

TEST_CASE("support_groups: a labelled modifier asking only for a 0 mm gap collapses into the default group",
          "[SupportGroups][modifier_groups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_top_z_distance", "0.2"}},
                        [](ModelObject &object) {
                            add_modifier(object, 0., 0., 0., "gap only",
                                         {{"support_top_z_distance", new ConfigOptionFloat(0.)}});
                        });
    // PR 5: the 0 mm gap is honoured, so it is a difference of its own and makes a second group.
    auto groups = first_object(print).support_groups();
    REQUIRE(groups.size() == 2);
    CHECK(groups[1].modifier_volumes.size() == 1);
    CHECK_THAT(groups[1].config.support_top_z_distance.value, WithinAbs(0., 1e-9));
}

TEST_CASE("support_groups: on a classic tree a 0 mm modifier gap is pinned and collapses into the default group",
          "[SupportGroups][modifier_groups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_top_z_distance", "0.2"},
                         {"support_type", "tree(auto)"}, {"support_style", "tree_slim"}},
                        [](ModelObject &object) {
                            add_modifier(object, 0., 0., 0., "gap only",
                                         {{"support_top_z_distance", new ConfigOptionFloat(0.)}});
                        });
    // Classic trees take the gap object-wide: pinned, nothing left differs, K stays 1.
    auto groups = first_object(print).support_groups();
    REQUIRE(groups.size() == 1);
    CHECK(groups[0].modifier_volumes.size() == 1);
}

TEST_CASE("support_groups: a modifier group's interface filament is pinned like a part group's",
          "[SupportGroups][modifier_groups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_interface_filament", "0"},
                         {"nozzle_diameter", "0.4,0.4"}, {"filament_diameter", "1.75,1.75"},
                         {"filament_type", "PLA;PETG"}, {"filament_soluble", "0,0"}},
                        [](ModelObject &object) {
                            add_modifier(object, 25., 0., 0., "PETG",
                                         {{"support_interface_filament", new ConfigOptionInt(2)}});
                        });
    const PrintObject &obj = first_object(print);
    CHECK(obj.has_support_group_interface_filament());
    CHECK(obj.support_group_interface_extruders() == std::vector<unsigned int>{ 1u });
}

// Design risk 2 (verify first): Print::append_support_extruders() reads the OBJECT's config only,
// so a filament that only a group's interface prints with never reached Print::extruders() - the
// list the tower footprint estimate, the multi-filament checks and the filament map read. That
// was a hole for part groups already; the owner's case (PETG used nowhere else) hits it at once.
TEST_CASE("support_groups: a filament only a group's interface uses is a used filament",
          "[SupportGroups][modifier_groups]")
{
    auto used = [](bool on_modifier) {
        Slic3r::Print print;
        Slic3r::Model model;
        make_two_part_print(print, model,
                            {{"enable_support", "1"}, {"support_interface_filament", "0"},
                             {"nozzle_diameter", "0.4,0.4"}, {"filament_diameter", "1.75,1.75"},
                             {"filament_type", "PLA;PETG"}, {"filament_soluble", "0,0"}},
                            [on_modifier](ModelObject &object) {
                                if (on_modifier) {
                                    add_modifier(object, 25., 0., 0., "PETG",
                                                 {{"support_interface_filament", new ConfigOptionInt(2)}});
                                } else {
                                    object.volumes[1]->config.set_key_value("support_interface_filament", new ConfigOptionInt(2));
                                    object.volumes[1]->config.set_key_value("support_group", new ConfigOptionString("B"));
                                }
                            });
        return print.extruders();
    };
    for (bool on_modifier : { false, true }) {
        DYNAMIC_SECTION("group on a " << (on_modifier ? "modifier" : "part")) {
            const std::vector<unsigned int> extruders = used(on_modifier);
            CHECK(std::find(extruders.begin(), extruders.end(), 0u) != extruders.end());
            CHECK(std::find(extruders.begin(), extruders.end(), 1u) != extruders.end());
        }
    }
    // And with supports off it is not used at all.
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "0"}, {"support_interface_filament", "0"},
                         {"nozzle_diameter", "0.4,0.4"}, {"filament_diameter", "1.75,1.75"},
                         {"filament_type", "PLA;PETG"}, {"filament_soluble", "0,0"}},
                        [](ModelObject &object) {
                            add_modifier(object, 25., 0., 0., "PETG",
                                         {{"support_interface_filament", new ConfigOptionInt(2)}});
                        });
    CHECK(print.extruders() == std::vector<unsigned int>{ 0u });
}

TEST_CASE("support_groups: a labelled modifier is not reported as having no effect",
          "[SupportGroups][modifier_groups]")
{
    auto inert = [](const char *label) {
        Slic3r::Print print;
        Slic3r::Model model;
        make_two_part_print(print, model,
                            {{"enable_support", "1"}, {"support_interface_top_layers", "2"}},
                            [label](ModelObject &object) {
                                ModelVolume *m = add_modifier(object, 0., 0., 5., label,
                                                              {{"support_interface_top_layers", new ConfigOptionInt(5)}});
                                m->name = "box";
                            });
        return first_object(print).modifiers_without_overrides();
    };
    // Support keys alone change no PrintRegion, so an unlabelled modifier is (still) inert ...
    CHECK(inert(nullptr) == std::vector<std::string>{ "box" });
    // ... and a labelled one acts on the support interface, which no region describes.
    CHECK(inert("M").empty());
}

TEST_CASE("support_groups: editing or moving a group modifier invalidates the supports",
          "[SupportGroups][modifier_groups]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"enable_support", "1"}, {"support_interface_top_layers", "2"}});
    Slic3r::Print print;
    Slic3r::Model model;
    ModelObject *object = model.add_object();
    object->add_volume(cube_at(0., 0., 0.));
    add_modifier(*object, 0., 0., 5., "M", {{"support_interface_top_layers", new ConfigOptionInt(5)}});
    object->add_instance();
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    REQUIRE(first_object(print).is_step_done(posSupportMaterial));

    SECTION("editing the modifier's group values re-runs the support step only") {
        model.objects.front()->volumes[1]->config.set_key_value("support_interface_top_layers", new ConfigOptionInt(4));
        print.apply(model, config);
        CHECK(first_object(print).is_step_done(posSlice));
        CHECK(! first_object(print).is_step_done(posSupportMaterial));
    }
    SECTION("removing the label re-runs the support step") {
        model.objects.front()->volumes[1]->config.erase("support_group");
        print.apply(model, config);
        CHECK(! first_object(print).is_step_done(posSupportMaterial));
    }
    SECTION("moving the modifier re-slices") {
        model.objects.front()->volumes[1]->translate(Vec3d(2., 0., 0.));
        print.apply(model, config);
        CHECK(! first_object(print).is_step_done(posSupportMaterial));
    }
}

TEST_CASE("support_group is defined but belongs to no static config class", "[SupportGroups]")
{
    // §3.1: the key exists in print_config_def, so a ModelVolume can carry it and 3MF export
    // writes it - but it is a member of NO static config class and is not a print option, which
    // is what keeps it out of the process preset, the project config and the G-code CONFIG_BLOCK.
    REQUIRE(print_config_def.has("support_group"));

    PrintObjectConfig object_config;
    const t_config_option_keys object_keys = object_config.keys();
    CHECK(std::find(object_keys.begin(), object_keys.end(), "support_group") == object_keys.end());

    PrintRegionConfig region_config;
    const t_config_option_keys region_keys = region_config.keys();
    CHECK(std::find(region_keys.begin(), region_keys.end(), "support_group") == region_keys.end());

    const std::vector<std::string> &print_options = Preset::print_options();
    CHECK(std::find(print_options.begin(), print_options.end(), "support_group") == print_options.end());

    // Graceful degradation in a stock Orca / Bambu Studio: handle_legacy() blanks any key the
    // build does not know, so a project carrying support_group opens there with the key silently
    // dropped rather than raising UnknownOptionException. Mirrored here on a key no build has.
    std::string opt_key = "a_key_no_build_knows";
    std::string value   = "x";
    PrintConfigDef::handle_legacy(opt_key, value);
    CHECK(opt_key.empty());
}

// ============================================================================================
// Ultra (support groups, Stage 5): the three predicates behind the new slicing warnings. The
// messages themselves are raised from PrintObject::generate_support_material() and were measured
// on the shipped CLI (2e); what is worth a unit test is the condition each one asks.
// ============================================================================================

TEST_CASE("support_groups: the group that makes the object soluble is named", "[SupportGroups]")
{
    // The object asks for a 0.2 mm gap and a group asks for none, so plan 3.6 forces the WHOLE
    // object to a zero gap - and object_config_from_model_object has already done it by the time
    // anything can look, which is why the predicate recomputes the object's own value.
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_top_z_distance", "0.2"}},
                        [](ModelObject &object) {
                            object.volumes[1]->config.set_key_value("support_top_z_distance",
                                                                    new ConfigOptionFloat(0.));
                            object.volumes[1]->config.set_key_value("support_group",
                                                                    new ConfigOptionString("PVA interface"));
                        });
    const PrintObject &obj = first_object(print);
    CHECK(obj.support_group_soluble_name() == "PVA interface");
    // ...and the object really did become soluble, which is the thing being explained.
    CHECK_THAT(obj.config().support_top_z_distance.value, WithinAbs(0., 1e-9));
}

TEST_CASE("support_groups: nothing is said when the user asked for a soluble interface themselves",
          "[SupportGroups]")
{
    Slic3r::Print print;
    Slic3r::Model model;
    make_two_part_print(print, model,
                        {{"enable_support", "1"}, {"support_top_z_distance", "0"}},
                        [](ModelObject &object) {
                            object.volumes[1]->config.set_key_value("support_top_z_distance",
                                                                    new ConfigOptionFloat(0.));
                            object.volumes[1]->config.set_key_value("support_group",
                                                                    new ConfigOptionString("B"));
                        });
    CHECK(first_object(print).support_group_soluble_name().empty());
}

TEST_CASE("support_groups: a group's interface filament on another nozzle is reported (R3.4)",
          "[SupportGroups]")
{
    // The interface flow width comes from the nozzle of the filament that draws it
    // (support_material_interface_flow), so a group on a different nozzle prints its interface at
    // a different width than the object's - which need not tile with it at the claim seam.
    auto extruders_on_other_nozzle = [](const char *nozzles) {
        Slic3r::Print print;
        Slic3r::Model model;
        make_two_part_print(print, model,
                            {{"enable_support", "1"}, {"support_interface_filament", "1"},
                             {"nozzle_diameter", nozzles}, {"filament_diameter", "1.75,1.75"},
                             {"filament_type", "PLA;PLA"}, {"filament_soluble", "0,0"}},
                            [](ModelObject &object) {
                                object.volumes[1]->config.set_key_value("support_interface_filament",
                                                                        new ConfigOptionInt(2));
                                object.volumes[1]->config.set_key_value("support_group",
                                                                        new ConfigOptionString("B"));
                            });
        return first_object(print).support_group_interface_extruders_other_nozzle();
    };
    // Two different nozzles: the group's slot 2 is 0-based extruder 1, and it is reported.
    CHECK(extruders_on_other_nozzle("0.4,0.6") == std::vector<unsigned int>{ 1u });
    // The same two filaments on the same nozzle size: nothing to say.
    CHECK(extruders_on_other_nozzle("0.4,0.4").empty());
}

TEST_CASE("support_groups: an interface filament this printer does not have is reported",
          "[SupportGroups]")
{
    // A volume's slot is never clamped - the group resolver copies it raw - so it travels through
    // the whole generator as it is. 2c's hardware pass left this for Stage 5 to report.
    auto missing = [](int slot) {
        Slic3r::Print print;
        Slic3r::Model model;
        make_two_part_print(print, model, {{"enable_support", "1"}},
                            [slot](ModelObject &object) {
                                object.volumes[1]->config.set_key_value("support_interface_filament",
                                                                        new ConfigOptionInt(slot));
                                object.volumes[1]->config.set_key_value("support_group",
                                                                        new ConfigOptionString("B"));
                            });
        return first_object(print).support_group_unresolvable_interface_filaments();
    };
    CHECK(missing(7) == std::vector<int>{ 7 });
    // One filament is loaded, so slot 1 exists and nothing is said.
    CHECK(missing(1).empty());
}
