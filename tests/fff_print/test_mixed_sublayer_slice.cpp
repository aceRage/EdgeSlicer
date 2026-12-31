// Mixed color sublayer, phase 1 (tests/design_mixed_color_sublayer.md): a painted cube sliced with a Ratio row.
// The plan has one pass per component at its sub-Z (heights sum to the layer height), the first layer is not
// split, the start component alternates, the G-code has no extra layer-change markers and each component's
// extrusion follows the row's ratio. The same-diameter rule refuses a mix across nozzle sizes.

#include <catch2/catch.hpp>

#include "libslic3r/AdaptiveLayerMerge.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/MixedSublayer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/NozzleProcess.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <map>
#include <set>
#include <tuple>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

// MixedFilamentManager's auto-generated pairs are a process-wide switch: off for a test, restored after it.
struct MixsubAutoGenerateOff
{
    bool saved { MixedFilamentManager::auto_generate_enabled() };
    MixsubAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(false); }
    ~MixsubAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(saved); }
};

// Two physical filaments on a two-head tool changer (no shared nozzle, no prime tower) and one mixed row
// A = 1, B = 2 with 30 % B. The row is virtual filament 3.
DynamicPrintConfig mixed_sublayer_config(bool enable_ratio, bool local_z, const std::vector<double> &nozzles = { 0.4, 0.4 })
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75 };
    config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FF0000", "#0000FF" };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = nozzles;
    config.option<ConfigOptionFloats>("min_layer_height")->values  = { 0.04, 0.04 };
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
    for (const char *key : { "line_width", "initial_layer_line_width", "outer_wall_line_width", "inner_wall_line_width",
                             "top_surface_line_width", "sparse_infill_line_width", "internal_solid_infill_line_width" })
        if (auto *opt = config.option<ConfigOptionFloatOrPercent>(key); opt != nullptr) {
            opt->value   = 0.42;
            opt->percent = false;
        }
    config.set_deserialize_strict({
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "use_relative_e_distances", "1" },
        { "enable_mixed_color_sublayer", enable_ratio ? "1" : "0" },
        { "dithering_local_z_mode", local_z ? "1" : "0" },
    });

    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 30, { "#FF0000", "#0000FF" });
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    return config;
}

// A 10 x 10 x 3 mm cube painted all over with the mixed row (filament 3 unless told otherwise).
const PrintObject *slice_painted_cube(Print &print, Model &model, const DynamicPrintConfig &config, bool process = true, int painted_state = 3)
{
    ModelObject *object = model.add_object();
    object->name        = "mixed_cube";
    ModelVolume *v      = object->add_volume(TriangleMesh(its_make_cube(10., 10., 3.)));
    v->config.set("extruder", 1);
    TriangleSelector selector(v->mesh());
    for (int f = 0; f < int(v->mesh().its.indices.size()); ++f)
        selector.set_facet(f, EnforcerBlockerType(painted_state));
    REQUIRE(v->mmu_segmentation_facets.set(selector));
    object->add_instance();
    object->ensure_on_bed();
    print.apply(model, config);
    print.set_status_silent();
    if (process)
        print.process();
    REQUIRE(!print.objects().empty());
    return print.objects().front();
}

} // namespace

TEST_CASE("Mixed sublayer: Ratio plan on a painted cube", "[MixedSublayer][Slice]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    Print              print;
    Model              model;
    const PrintObject *object = slice_painted_cube(print, model, mixed_sublayer_config(true, false));
    const auto        &intervals = object->local_z_intervals();
    const auto        &plans     = object->local_z_sublayer_plan();
    REQUIRE(!intervals.empty());

    size_t       ratio_layers = 0;
    unsigned int last_top     = 0;
    double       total_a = 0., total_b = 0., total_h = 0.;
    for (const LocalZInterval &interval : intervals) {
        INFO("layer " << interval.layer_id);
        if (interval.layer_id == 0) {
            // The first layer is never split.
            CHECK_FALSE(local_z_interval_has_passes(interval, plans));
            continue;
        }
        if (!local_z_interval_has_passes(interval, plans))
            continue;
        ++ratio_layers;
        double       sum = 0.;
        double       a = 0., b = 0.;
        unsigned int first_extruder = 0, last_extruder = 0;
        for (size_t i = interval.first_sublayer_idx; i < interval.first_sublayer_idx + interval.sublayer_count; ++i) {
            const SubLayerPlan &plan = plans[i];
            REQUIRE(plan.ratio_pass);
            CHECK_THAT(plan.flow_height, WithinAbs(plan.z_hi - plan.z_lo, 1e-9));
            CHECK_THAT(plan.print_z, WithinAbs(plan.z_hi, 1e-9));
            sum += plan.flow_height;
            unsigned int extruder = 0;
            for (size_t e = 0; e < plan.painted_masks_by_extruder.size(); ++e)
                if (!plan.painted_masks_by_extruder[e].empty())
                    extruder = unsigned(e + 1);
            REQUIRE(extruder != 0);
            (extruder == 1 ? a : b) += plan.flow_height;
            if (first_extruder == 0)
                first_extruder = extruder;
            last_extruder = extruder;
        }
        CHECK_THAT(sum, WithinAbs(interval.base_height, 1e-9));
        total_a += a;
        total_b += b;
        total_h += interval.base_height;
        CHECK(plans[interval.first_sublayer_idx + interval.sublayer_count - 1].ratio_last_pass);
        // Alternating order: a layer printed by both components starts with the one that ended the layer below.
        // The top layer uses the ascending (Bambu Studio) order, so the higher id is on top. A layer whose thin
        // pass fell under the nozzle's minimum layer height is printed by one component (D5 carry-over).
        const bool top = interval.layer_id + 1 == object->layer_count();
        if (interval.sublayer_count >= 2) {
            if (last_top != 0 && !top)
                CHECK(first_extruder == last_top);
            if (top)
                CHECK(last_extruder == 2);
        }
        last_top = last_extruder;
    }
    CHECK(ratio_layers + 1 == object->layer_count());
    // Over the split layers each component prints its share to within one thin pass (the carry is bounded).
    REQUIRE(total_h > 0.);
    CHECK_THAT(total_b, WithinAbs(0.3 * total_h, 0.1));
    CHECK_THAT(total_a + total_b, WithinAbs(total_h, 1e-6));
}

TEST_CASE("Mixed sublayer: Ratio G-code keeps one layer change per layer", "[MixedSublayer][Slice]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    Print       print;
    Model       model;
    slice_painted_cube(print, model, mixed_sublayer_config(true, false), false);
    const std::string gcode = Test::gcode(print);
    REQUIRE(!gcode.empty());
    const PrintObject *object = print.objects().front();

    const std::string layer_tag = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change);
    size_t            layer_changes = 0;
    size_t            m73_layer     = 0;
    size_t            toolchanges   = 0;
    int               tool          = -1;
    std::map<int, double> extruded_after_first_layer;
    std::istringstream    in(gcode);
    std::string           line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(layer_tag, 0) == 0) {
            ++layer_changes;
            continue;
        }
        if (line.rfind("M73 L", 0) == 0) {
            ++m73_layer;
            continue;
        }
        if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
            tool = std::atoi(line.c_str() + 1);
            ++toolchanges;
            continue;
        }
        if (layer_changes < 2 || tool < 0 || line.rfind("G1 ", 0) != 0)
            continue;
        if (line.find(" X") == std::string::npos && line.find(" Y") == std::string::npos)
            continue;
        const size_t epos = line.find(" E");
        if (epos == std::string::npos)
            continue;
        const double e = std::atof(line.c_str() + epos + 2);
        if (e > 0.)
            extruded_after_first_layer[tool] += e;
    }
    // Sub-passes move Z inside the layer; they never announce a layer.
    CHECK(layer_changes == object->layer_count());
    CHECK((m73_layer == 0 || m73_layer <= object->layer_count() + 1));
    // Alternating order: one change per layer (the next layer starts with the filament that ended this one, and
    // the layer's nominal extruder is that filament), plus the start and the first layer's cadence pick.
    CHECK(toolchanges <= object->layer_count() + 3);
    REQUIRE(extruded_after_first_layer.count(0) == 1);
    REQUIRE(extruded_after_first_layer.count(1) == 1);
    const double share_b = extruded_after_first_layer[1] / (extruded_after_first_layer[0] + extruded_after_first_layer[1]);
    CHECK_THAT(share_b, WithinAbs(0.3, 0.05));
}

// The passes of a layer leave one of the mix's filaments loaded, and the layer goes on with that one. The skirt was kept for
// the filament the tool ordering put first, and left out when that was another: a draft shield with gaps in it.
TEST_CASE("Mixed sublayer: the draft shield is on every layer beside a mix printed in thinner layers", "[MixedSublayer][Slice][SkirtBrim]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    const bool                  sublayers = GENERATE(true, false);
    CAPTURE(sublayers);
    // Three filaments; the mix of the first two is filament 4.
    DynamicPrintConfig config = mixed_sublayer_config(sublayers, false, { 0.4, 0.4, 0.4 });
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4, 0.4 };
    config.option<ConfigOptionFloats>("min_layer_height")->values  = { 0.04, 0.04, 0.04 };
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75, 1.75 };
    const std::vector<std::string> colours{ "#FF0000", "#0000FF", "#00FF00" };
    config.option<ConfigOptionStrings>("filament_colour")->values = colours;
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, colours);
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    config.set_deserialize_strict({ { "dithering_local_z_whole_objects", "1" }, { "draft_shield", "enabled" }, { "skirt_loops", "1" },
                                    { "skirt_type", "combined" }, { "brim_type", "no_brim" } });

    Model model;
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name        = i == 0 ? "mix" : "plain";
        object->add_volume(TriangleMesh(its_make_cube(10., 10., 3.)));
        object->config.set("extruder", i == 0 ? 4 : 3);
        object->add_instance()->set_offset(Vec3d(80. + 30. * i, 100., 0.));
        object->ensure_on_bed();
    }
    Print print;
    print.apply(model, config);
    print.set_status_silent();
    const std::string gcode = Test::gcode(print);
    size_t            passes = 0;
    for (const LocalZInterval &interval : print.objects().front()->local_z_intervals())
        passes += local_z_interval_has_passes(interval, print.objects().front()->local_z_sublayer_plan());
    CHECK((passes > 0) == sublayers);

    const std::string layer_tag = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change);
    std::vector<int>  shield; // per layer: how often it is laid
    std::istringstream in(gcode);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(layer_tag, 0) == 0)
            shield.push_back(0);
        else if (line == ";TYPE:Skirt" && !shield.empty())
            ++shield.back();
    }
    CHECK(shield == std::vector<int>(15, 1));
}

TEST_CASE("Mixed sublayer: off path plans as before", "[MixedSublayer][Slice]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    SECTION("both keys off: no sub-layer plan")
    {
        Print              print;
        Model              model;
        const PrintObject *object = slice_painted_cube(print, model, mixed_sublayer_config(false, false));
        CHECK(object->local_z_intervals().empty());
    }
    SECTION("Subdivide Mix Layer only: Local-Z passes, none of them Ratio")
    {
        Print              print;
        Model              model;
        const PrintObject *object = slice_painted_cube(print, model, mixed_sublayer_config(false, true));
        const auto        &plans  = object->local_z_sublayer_plan();
        CHECK(!plans.empty());
        for (const SubLayerPlan &plan : plans)
            CHECK_FALSE(plan.ratio_pass);
    }
    SECTION("both on: Subdivide wins")
    {
        Print              print;
        Model              model;
        const PrintObject *object = slice_painted_cube(print, model, mixed_sublayer_config(true, true));
        for (const SubLayerPlan &plan : object->local_z_sublayer_plan())
            CHECK_FALSE(plan.ratio_pass);
    }
}

TEST_CASE("Mixed sublayer: a mix across nozzle diameters is refused", "[MixedSublayer][Slice]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    Print print;
    Model model;
    slice_painted_cube(print, model, mixed_sublayer_config(true, false, { 0.4, 0.6 }), false);
    const StringObjectException err = print.validate();
    CHECK(err.string.find("same nozzle diameter") != std::string::npos);

    // The same printer without the sub-layer setting is not refused for it.
    Print print_off;
    Model model_off;
    slice_painted_cube(print_off, model_off, mixed_sublayer_config(false, false, { 0.4, 0.6 }), false);
    CHECK(print_off.validate().string.find("same nozzle diameter") == std::string::npos);
}

TEST_CASE("Mixed sublayer: no cost warning per mixed filament on a single nozzle", "[MixedSublayer][Slice]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    DynamicPrintConfig config = mixed_sublayer_config(true, false);
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    Print print;
    Model model;
    slice_painted_cube(print, model, config, false);
    std::vector<StringObjectException> warnings;
    print.validate(&warnings);
    for (const StringObjectException &warning : warnings) {
        INFO(warning.string);
        CHECK(warning.opt_key != "enable_mixed_color_sublayer");
    }
}

// ---- Phase 3 ----------------------------------------------------------------------------------------------

namespace {

// Four heads, 0.4 0.4 0.8 0.8 (an H3C-like mixed-diameter plate), one filament each, 0.2 mm layers. The mixed row
// 3 + 4 at 30 % (virtual filament 5) prints through the two 0.8 nozzles, so AdaptiveLayerMerge bands its region.
DynamicPrintConfig alm_mixed_config(bool enable_ratio = true)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(4);
    config.set_num_filaments(4);
    config.set_deserialize_strict({
        { "nozzle_diameter", "0.4,0.4,0.8,0.8" },
        { "filament_diameter", "1.75,1.75,1.75,1.75" },
        { "filament_map", "1,2,3,4" },
        { "single_extruder_multi_material", "0" },
        { "enable_prime_tower", "0" },
        { "enable_support", "0" },
        { "enable_arc_fitting", "0" },
        { "wall_generator", "classic" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "min_layer_height", "0.08,0.08,0.1,0.1" },
        { "max_layer_height", "0.28,0.28,0.56,0.56" },
        { "brim_type", "no_brim" },
        { "skirt_loops", "0" },
        { "use_relative_e_distances", "1" },
        { "enable_mixed_color_sublayer", enable_ratio ? "1" : "0" },
        { "dithering_local_z_mode", "0" },
    });
    config.option<ConfigOptionStrings>("filament_colour")->values = { "#FF0000", "#00FF00", "#0000FF", "#FFFF00" };
    MixedFilamentManager mgr;
    mgr.add_custom_filament(3, 4, 30, { "#FF0000", "#00FF00", "#0000FF", "#FFFF00" });
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    return config;
}

// One extrusion move of the G-code: its layer (by layer-change tag), its Z, the top of the layer below (;Z: of the
// previous layer), the tool, the role and the E.
struct GExtrusion
{
    size_t      layer { 0 };
    double      z { 0. };
    double      prev_top { 0. };
    int         tool { -1 };
    std::string role;
    double      e { 0. };
};

std::vector<GExtrusion> gcode_extrusions(const std::string &gcode)
{
    const std::string layer_tag = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change);
    const std::string role_tag  = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
    std::vector<GExtrusion> out;
    long        layer = -1;
    double      z = 0., top = 0., prev_top = 0.;
    int         tool = -1;
    std::string role;
    std::istringstream in(gcode);
    std::string        line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(layer_tag, 0) == 0) {
            ++layer;
            continue;
        }
        if (line.rfind(";Z:", 0) == 0) {
            prev_top = top;
            top      = std::atof(line.c_str() + 3);
            continue;
        }
        if (line.rfind(role_tag, 0) == 0) {
            role = line.substr(role_tag.size());
            continue;
        }
        if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
            tool = std::atoi(line.c_str() + 1);
            continue;
        }
        if (line.size() < 3 || line[0] != 'G' || !(line[1] == '0' || line[1] == '1' || line[1] == '2' || line[1] == '3') || line[2] != ' ')
            continue;
        const std::string code = line.substr(0, line.find(';'));
        bool              xy   = false;
        double            e    = 0.;
        std::istringstream words(code);
        std::string        w;
        while (words >> w) {
            if (w.empty())
                continue;
            if (w[0] == 'Z')
                z = std::atof(w.c_str() + 1);
            else if (w[0] == 'X' || w[0] == 'Y')
                xy = true;
            else if (w[0] == 'E')
                e = std::atof(w.c_str() + 1);
        }
        if (xy && e > 0. && layer >= 0)
            out.push_back({ size_t(layer), z, prev_top, tool, role, e });
    }
    return out;
}

std::map<size_t, double> e_per_layer(const std::vector<GExtrusion> &moves)
{
    std::map<size_t, double> out;
    for (const GExtrusion &m : moves)
        out[m.layer] += m.e;
    return out;
}

bool is_infill_role(const std::string &role)
{
    std::string r = role;
    std::transform(r.begin(), r.end(), r.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return r.find("infill") != std::string::npos || r.find("bridge") != std::string::npos || r.find("surface") != std::string::npos ||
           r.find("ironing") != std::string::npos;
}

// Every layer of `a` extrudes what the same layer of `b` does, within 3 % (or 0.05 mm of filament).
void check_same_e_per_layer(const std::map<size_t, double> &a, const std::map<size_t, double> &b)
{
    REQUIRE(a.size() == b.size());
    for (const auto &[layer, e] : b) {
        INFO("layer " << layer);
        const auto it = a.find(layer);
        REQUIRE(it != a.end());
        CHECK_THAT(it->second, WithinAbs(e, std::max(0.05, 0.03 * e)));
    }
}

// Every extrusion move prints at or above the top of the layer below: a band pass never ploughs into what the layer
// under it printed.
void check_no_extrusion_below_previous_layer(const std::vector<GExtrusion> &moves)
{
    size_t below = 0;
    for (const GExtrusion &m : moves)
        if (m.layer > 0 && m.z < m.prev_top - 1e-3) {
            if (below++ < 5)
                UNSCOPED_INFO("layer " << m.layer << " z " << m.z << " below " << m.prev_top << " role " << m.role);
        }
    CHECK(below == 0);
}

// The planned Ratio passes of an object, as comparable records.
std::vector<std::tuple<size_t, double, double, double, int, bool>> ratio_plan_records(const PrintObject &object)
{
    std::vector<std::tuple<size_t, double, double, double, int, bool>> out;
    for (const SubLayerPlan &plan : object.local_z_sublayer_plan()) {
        int extruder = -1;
        for (size_t e = 0; e < plan.painted_masks_by_extruder.size(); ++e)
            if (!plan.painted_masks_by_extruder[e].empty())
                extruder = int(e);
        out.emplace_back(plan.layer_id, plan.z_lo, plan.z_hi, plan.flow_height, extruder, plan.ratio_pass);
    }
    return out;
}

// Slices the plate: a plain cube on filament 1 (0.4 nozzle, so the merge is live) and the given volumes painted with
// `state`. Returns the painted object.
const PrintObject *slice_alm_plate(Print &print, Model &model, const DynamicPrintConfig &config, int state,
                                   const std::vector<std::pair<Vec3d, Vec3d>> &boxes)
{
    ModelObject *plain = model.add_object();
    plain->name        = "plain_04";
    plain->add_volume(TriangleMesh(its_make_cube(10., 10., 3.)));
    plain->volumes.front()->config.set("extruder", 1);
    plain->add_instance()->set_offset(Vec3d(40., 40., 0.));
    plain->ensure_on_bed();

    ModelObject *object = model.add_object();
    object->name        = "mixed_part";
    for (const auto &box : boxes) {
        TriangleMesh mesh(its_make_cube(box.second.x(), box.second.y(), box.second.z()));
        mesh.translate(box.first.cast<float>());
        ModelVolume *v = object->add_volume(std::move(mesh));
        v->config.set("extruder", 1);
        TriangleSelector selector(v->mesh());
        for (int f = 0; f < int(v->mesh().its.indices.size()); ++f)
            selector.set_facet(f, EnforcerBlockerType(state));
        REQUIRE(v->mmu_segmentation_facets.set(selector));
    }
    object->add_instance()->set_offset(Vec3d(80., 80., 0.));
    object->ensure_on_bed();
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    for (const PrintObject *po : print.objects())
        if (po->model_object()->name == "mixed_part")
            return po;
    FAIL("no mixed part");
    return nullptr;
}

} // namespace

TEST_CASE("Mixed sublayer: Ratio passes conserve each layer's extrusion, bridges included", "[MixedSublayer][Slice][P3]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    // The same painted 10 x 10 x 6 cube printed whole-layer (key off: cadence) and as Ratio passes: the passes re-extrude
    // the same paths with flow x pass / layer height, so every layer extrudes the same filament.
    Print print_on, print_off;
    Model model_on, model_off;
    auto  tall_cube = [](Print &print, Model &model, const DynamicPrintConfig &config) {
        ModelObject *object = model.add_object();
        object->name        = "mixed_cube";
        ModelVolume *v      = object->add_volume(TriangleMesh(its_make_cube(10., 10., 6.)));
        v->config.set("extruder", 1);
        TriangleSelector selector(v->mesh());
        for (int f = 0; f < int(v->mesh().its.indices.size()); ++f)
            selector.set_facet(f, EnforcerBlockerType(3));
        REQUIRE(v->mmu_segmentation_facets.set(selector));
        object->add_instance();
        object->ensure_on_bed();
        print.apply(model, config);
        print.set_status_silent();
    };
    tall_cube(print_on, model_on, mixed_sublayer_config(true, false));
    tall_cube(print_off, model_off, mixed_sublayer_config(false, false));
    const std::vector<GExtrusion> on  = gcode_extrusions(Test::gcode(print_on));
    const std::vector<GExtrusion> off = gcode_extrusions(Test::gcode(print_off));
    REQUIRE(!on.empty());
    // A bridge is among the paths the passes re-extrude.
    CHECK(std::any_of(on.begin(), on.end(), [](const GExtrusion &m) { return m.role.find("ridge") != std::string::npos; }));
    check_same_e_per_layer(e_per_layer(on), e_per_layer(off));
    check_no_extrusion_below_previous_layer(on);
}

TEST_CASE("Mixed sublayer: Ratio passes split AdaptiveLayerMerge bands (D9)", "[MixedSublayer][Slice][P3]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    Print print;
    Model model;
    const PrintObject *object = slice_alm_plate(print, model, alm_mixed_config(), 5, { { Vec3d::Zero(), Vec3d(10., 10., 3.) } });
    REQUIRE(print.uses_multiple_nozzle_diameters());

    const auto &intervals = object->local_z_intervals();
    const auto &plans     = object->local_z_sublayer_plan();
    REQUIRE(!intervals.empty());
    size_t banded = 0, swallowed = 0;
    for (const LocalZInterval &interval : intervals) {
        INFO("layer " << interval.layer_id << " z_lo " << interval.z_lo << " z_hi " << interval.z_hi);
        if (interval.layer_id == 0)
            continue;
        double span = 0., first_top = -1., lowest = interval.z_hi;
        size_t ratio_passes = 0;
        for (size_t i = interval.first_sublayer_idx; i < interval.first_sublayer_idx + interval.sublayer_count && i < plans.size(); ++i) {
            const SubLayerPlan &plan = plans[i];
            if (!plan.ratio_pass)
                continue;
            ++ratio_passes;
            span += plan.flow_height;
            lowest = std::min(lowest, plan.z_lo);
            if (first_top < 0.)
                first_top = plan.z_hi;
            CHECK_THAT(plan.flow_height, WithinAbs(plan.z_hi - plan.z_lo, 1e-9));
        }
        if (ratio_passes == 0) {
            if (interval.has_mixed_paint)
                ++swallowed;
            continue;
        }
        CHECK_THAT(lowest, WithinAbs(interval.z_hi - span, 1e-6));
        if (span > interval.base_height + 1e-6) {
            ++banded;
            CHECK(first_top >= interval.z_lo - 1e-6);
        }
    }
    INFO("banded " << banded << " swallowed " << swallowed);
    CHECK(banded > 0);
    CHECK(swallowed > 0);

    // G-code: one layer change per layer, nothing extruded below the layer under it, and every layer extrudes what the
    // same plate extrudes with the region painted in one 0.8 filament (the same merge bands, printed whole).
    const std::vector<GExtrusion> moves = gcode_extrusions(Test::gcode(print));
    REQUIRE(!moves.empty());
    check_no_extrusion_below_previous_layer(moves);
    Print print_ref;
    Model model_ref;
    slice_alm_plate(print_ref, model_ref, alm_mixed_config(), 3, { { Vec3d::Zero(), Vec3d(10., 10., 3.) } });
    check_same_e_per_layer(e_per_layer(moves), e_per_layer(gcode_extrusions(Test::gcode(print_ref))));

    // Planning again (a perimeter-only re-run) gives the same plan: the band split starts from the slice-time plan.
    const auto before = ratio_plan_records(*object);
    const_cast<PrintObject *>(object)->adapt_local_z_ratio_plan_to_merge_bands();
    CHECK(ratio_plan_records(*object) == before);
}

TEST_CASE("Mixed sublayer: a stepped part on a 0.4 + 0.8 plate splits every band patch on its own height", "[MixedSublayer][Slice][P3]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    // A 10 x 10 x 2.1 base with a 5 x 5 tower to 3.7: the step and the odd heights leave band tops, single steps and
    // swallowed footprints next to each other on the same layers.
    const std::vector<std::pair<Vec3d, Vec3d>> boxes { { Vec3d::Zero(), Vec3d(10., 10., 2.1) }, { Vec3d(0., 0., 2.1), Vec3d(5., 5., 1.6) } };
    Print print, print_ref;
    Model model, model_ref;
    const PrintObject *object = slice_alm_plate(print, model, alm_mixed_config(), 5, boxes);
    const std::vector<GExtrusion> moves = gcode_extrusions(Test::gcode(print));
    REQUIRE(!moves.empty());
    check_no_extrusion_below_previous_layer(moves);
    slice_alm_plate(print_ref, model_ref, alm_mixed_config(), 3, boxes);
    check_same_e_per_layer(e_per_layer(moves), e_per_layer(gcode_extrusions(Test::gcode(print_ref))));
    // Every Ratio pass group of a layer ends at the layer's top.
    for (const LocalZInterval &interval : object->local_z_intervals())
        for (size_t i = interval.first_sublayer_idx; i < interval.first_sublayer_idx + interval.sublayer_count; ++i) {
            const SubLayerPlan &plan = object->local_z_sublayer_plan()[i];
            if (plan.ratio_pass && plan.ratio_last_pass)
                CHECK_THAT(plan.z_hi, WithinAbs(interval.z_hi, 1e-6));
        }
}

TEST_CASE("Mixed sublayer: feature off on a 0.4 + 0.8 plate leaves the mixed region unmerged, as before", "[MixedSublayer][Slice][P3]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    // Key off and the row on Auto: the region keeps its virtual id for the merge (no band patch on it), as before P3.
    Print print;
    Model model;
    const PrintObject *object = slice_alm_plate(print, model, alm_mixed_config(false), 5, { { Vec3d::Zero(), Vec3d(10., 10., 3.) } });
    CHECK(object->local_z_intervals().empty());
    size_t band_patches = 0;
    for (size_t region_id = 0; region_id < object->num_printing_regions(); ++region_id) {
        if (object->printing_region(region_id).config().wall_filament.value != 5)
            continue;
        for (const Layer *layer : object->layers())
            if (region_id < layer->regions().size())
                for (const AdaptiveMergePatch &patch : layer->get_region(int(region_id))->adaptive_merge_patches)
                    if (patch.group_top && patch.merged_height > layer->height + 1e-6)
                        ++band_patches;
    }
    CHECK(band_patches == 0);
}

TEST_CASE("Mixed sublayer: Ratio and Subdivide rows on one layer", "[MixedSublayer][Slice][P3]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    DynamicPrintConfig config = mixed_sublayer_config(false, false, { 0.4, 0.4, 0.4 });
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75, 1.75 };
    config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FF0000", "#0000FF", "#00FF00" };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4, 0.4 };
    config.option<ConfigOptionFloats>("min_layer_height")->values  = { 0.04, 0.04, 0.04 };
    // Row 4 = 1 + 2 at 30 % as Ratio, row 5 = 2 + 3 at 50 % as Subdivide (per-row methods, process keys off).
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 30, { "#FF0000", "#0000FF", "#00FF00" });
    mgr.add_custom_filament(2, 3, 50, { "#FF0000", "#0000FF", "#00FF00" });
    REQUIRE(mgr.mixed_filaments().size() == 2);
    mgr.mixed_filaments()[0].sublayer_method = int(MixedSublayerMethod::Ratio);
    mgr.mixed_filaments()[1].sublayer_method = int(MixedSublayerMethod::Subdivide);
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));

    Print        print;
    Model        model;
    ModelObject *object_m = model.add_object();
    object_m->name        = "two_rows";
    ModelVolume *v        = object_m->add_volume(TriangleMesh(its_make_cube(10., 10., 3.)));
    v->config.set("extruder", 1);
    TriangleSelector selector(v->mesh());
    const indexed_triangle_set &its = v->mesh().its;
    for (int f = 0; f < int(its.indices.size()); ++f) {
        const stl_triangle_vertex_indices &tri = its.indices[size_t(f)];
        const Vec3f n = (its.vertices[tri[1]] - its.vertices[tri[0]]).cross(its.vertices[tri[2]] - its.vertices[tri[0]]).normalized();
        // The -X half of the side walls takes the Ratio row, everything else the Subdivide row.
        selector.set_facet(f, EnforcerBlockerType(n.x() < -0.5f ? 4 : 5));
    }
    REQUIRE(v->mmu_segmentation_facets.set(selector));
    object_m->add_instance();
    object_m->ensure_on_bed();
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    const PrintObject *object = print.objects().front();
    const auto        &intervals = object->local_z_intervals();
    const auto        &plans     = object->local_z_sublayer_plan();

    size_t shared_layers = 0;
    std::map<size_t, std::vector<double>> ratio_tops; // by layer
    for (const LocalZInterval &interval : intervals) {
        if (!local_z_interval_has_passes(interval, plans))
            continue;
        bool   has_ratio = false, has_other = false;
        double ratio_sum = 0.;
        for (size_t i = interval.first_sublayer_idx; i < interval.first_sublayer_idx + interval.sublayer_count; ++i) {
            if (plans[i].ratio_pass) {
                has_ratio = true;
                ratio_sum += plans[i].flow_height;
                ratio_tops[interval.layer_id].push_back(plans[i].print_z);
            } else
                has_other = true;
        }
        if (has_ratio)
            CHECK_THAT(ratio_sum, WithinAbs(interval.base_height, 1e-9));
        if (has_ratio && has_other)
            ++shared_layers;
    }
    INFO("layers with both rows split: " << shared_layers);
    CHECK(shared_layers > 0);

    const std::string gcode = Test::gcode(print);
    REQUIRE(!gcode.empty());
    const std::string layer_tag = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change);
    size_t            layer_changes = 0;
    for (size_t pos = gcode.find(layer_tag); pos != std::string::npos; pos = gcode.find(layer_tag, pos + 1))
        ++layer_changes;
    CHECK(layer_changes == object->layer_count());

    // Infill policy: "Local-Z infill" is off, so infill (and top / bottom surfaces, bridges) prints either at the layer
    // top (the Subdivide row and the plain base, whole) or at a Ratio pass's Z (the Ratio row, split), never at a
    // Subdivide pass's Z.
    const std::vector<GExtrusion> moves = gcode_extrusions(gcode);
    size_t infill_checked = 0, off_policy = 0;
    for (const GExtrusion &m : moves) {
        if (!is_infill_role(m.role) || m.layer == 0 || m.layer >= object->layer_count())
            continue;
        ++infill_checked;
        const double top = object->get_layer(int(m.layer))->print_z;
        bool ok = std::abs(m.z - top) < 2e-3;
        for (double z : ratio_tops[m.layer])
            ok |= std::abs(m.z - z) < 2e-3;
        if (!ok && off_policy++ < 5)
            UNSCOPED_INFO("layer " << m.layer << " infill at z " << m.z << " role " << m.role);
    }
    CHECK(infill_checked > 0);
    CHECK(off_policy == 0);
    check_no_extrusion_below_previous_layer(moves);
}

TEST_CASE("Mixed sublayer: a Ratio component's heater stays on while its passes still print", "[MixedSublayer][Slice][P3]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    // Three heads with ooze prevention (a non-Bambu tool changer turns a tool off after its last layer). Filament 1
    // prints a plain base, then only inside the Ratio passes of the 1 + 2 row above it, in Bambu Studio order so it
    // never ends a layer again: its last use is the last Ratio pass, not the base.
    DynamicPrintConfig config = mixed_sublayer_config(true, false, { 0.4, 0.4, 0.4 });
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75, 1.75 };
    config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FF0000", "#0000FF", "#00FF00" };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4, 0.4 };
    config.option<ConfigOptionFloats>("min_layer_height")->values  = { 0.04, 0.04, 0.04 };
    config.set_deserialize_strict({ { "ooze_prevention", "1" } });
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 30, { "#FF0000", "#0000FF", "#00FF00" });
    mgr.mixed_filaments()[0].sublayer_bs_order = true;
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));

    Print        print;
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "base_and_mix";
    ModelVolume *base   = object->add_volume(TriangleMesh(its_make_cube(10., 10., 1.)));
    base->config.set("extruder", 1);
    TriangleMesh top_mesh(its_make_cube(10., 10., 2.));
    top_mesh.translate(Vec3f(0.f, 0.f, 1.f));
    ModelVolume *top = object->add_volume(std::move(top_mesh));
    top->config.set("extruder", 3);
    TriangleSelector selector(top->mesh());
    for (int f = 0; f < int(top->mesh().its.indices.size()); ++f)
        selector.set_facet(f, EnforcerBlockerType(4));
    REQUIRE(top->mmu_segmentation_facets.set(selector));
    object->add_instance();
    object->ensure_on_bed();
    print.apply(model, config);
    print.set_status_silent();
    const std::string gcode = Test::gcode(print);
    REQUIRE(!gcode.empty());

    // The last extrusion of each tool, and any "turned off" (S0 cooldown) command for it before that.
    std::map<int, size_t> last_extrusion;
    std::vector<std::pair<size_t, int>> cooldowns;
    std::istringstream in(gcode);
    std::string        line;
    int                tool = -1;
    for (size_t idx = 0; std::getline(in, line); ++idx) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1])))
            tool = std::atoi(line.c_str() + 1);
        else if (line.rfind("G1 ", 0) == 0 && line.find(" E") != std::string::npos && std::atof(line.c_str() + line.find(" E") + 2) > 0. &&
                 (line.find(" X") != std::string::npos || line.find(" Y") != std::string::npos) && tool >= 0)
            last_extrusion[tool] = idx;
        else if ((line.rfind("M104", 0) == 0 || line.rfind("G10", 0) == 0) && line.find("cooldown") != std::string::npos &&
                 line.find(" S0") != std::string::npos) {
            const size_t t = line.find(" T");
            cooldowns.emplace_back(idx, t == std::string::npos ? tool : std::atoi(line.c_str() + t + 2));
        }
    }
    REQUIRE(last_extrusion.count(0) == 1);
    for (const auto &[idx, t] : cooldowns) {
        INFO("tool " << t << " turned off at line " << idx);
        if (last_extrusion.count(t))
            CHECK(idx > last_extrusion[t]);
    }
}

namespace {

// Painted mixed cubes of the given heights side by side, with a Type2 prime tower and precise Z height on.
// The mixed row's two heads are separate nozzles, so a Ratio layer's pass changes are planned on the tower
// as Local-Z tool changes (D10 gives them the prime volume).
std::string slice_mixed_on_tower(Print &print, Model &model, const std::vector<double> &heights)
{
    DynamicPrintConfig config = mixed_sublayer_config(true, false);
    config.option<ConfigOptionBool>("enable_prime_tower")->value = true;
    config.set_deserialize_strict({
        { "wipe_tower_type", "type2" },
        { "precise_z_height", "1" },
        { "wipe_tower_x", "15" },
        { "wipe_tower_y", "15" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
    });
    double x = 100.;
    for (double height : heights) {
        ModelObject *object = model.add_object();
        object->name        = "mixed_cube";
        ModelVolume *v      = object->add_volume(TriangleMesh(its_make_cube(10., 10., height)));
        v->config.set("extruder", 1);
        TriangleSelector selector(v->mesh());
        for (int f = 0; f < int(v->mesh().its.indices.size()); ++f)
            selector.set_facet(f, EnforcerBlockerType(3));
        REQUIRE(v->mmu_segmentation_facets.set(selector));
        object->add_instance()->set_offset(Vec3d(x, 100., 0.));
        object->ensure_on_bed();
        x += 30.;
    }
    // A second apply, as the wipe tower tests do: the first one can still see one filament and drop the tower.
    print.apply(model, config);
    print.apply(model, config);
    print.set_status_silent();
    const std::string gcode = Test::gcode(print);
    REQUIRE(print.has_wipe_tower());
    return gcode;
}

// Z of every extruding move under the tower's feature tag.
std::vector<double> mixed_tower_extrusion_z(const std::string &gcode)
{
    std::vector<double> zs;
    bool                in_tower = false;
    GCodeReader         parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view raw = line.raw();
        if (raw.rfind(";TYPE:", 0) == 0)
            in_tower = raw.find("Prime tower") != std::string_view::npos;
        else if (in_tower && line.extruding(self) && (line.has_x() || line.has_y()))
            zs.emplace_back(self.z());
    });
    return zs;
}

size_t planned_local_z_tool_changes(const Print &print)
{
    size_t count = 0;
    for (const auto &layer : print.wipe_tower_data().local_z_tool_changes)
        count += layer.size();
    return count;
}

} // namespace

TEST_CASE("Mixed sublayer: Ratio layers on a prime tower print the tower at its own layers", "[MixedSublayer][Slice][WipeTower]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    // A Ratio layer's passes live inside one tool-ordering layer, so they never look like a precise-Z sliver
    // (Orca #17204) to the tower. With a second cube 3.15 mm tall, precise Z height leaves the 6 mm cube's
    // layers 0.01 to 0.05 mm above the short one's near its top, under the 0.04 mm minimum for some: those
    // join the tower layer below, and their Local-Z pass changes must print down on it too.
    const double short_height = GENERATE(0., 3.15);
    CAPTURE(short_height);
    std::vector<double> heights { 6. };
    if (short_height > 0.)
        heights.emplace_back(short_height);

    Print             print;
    Model             model;
    const std::string gcode = slice_mixed_on_tower(print, model, heights);
    REQUIRE(!gcode.empty());
    CHECK(planned_local_z_tool_changes(print) > 0);

    size_t              joined = 0;
    std::vector<double> tower_layer_z;
    for (const LayerTools &lt : print.wipe_tower_data().tool_ordering) {
        if (lt.joins_wipe_tower_layer_below()) {
            ++joined;
            CHECK(lt.print_z - lt.wipe_tower_print_z < 0.04);
        } else if (lt.has_wipe_tower)
            tower_layer_z.emplace_back(lt.print_z);
    }
    if (short_height == 0.)
        CHECK(joined == 0);
    else
        CHECK(joined > 0);

    const std::vector<double> zs = mixed_tower_extrusion_z(gcode);
    REQUIRE_FALSE(zs.empty());
    size_t             off_layer = 0;
    std::ostringstream off_layer_z;
    for (double z : zs)
        if (std::none_of(tower_layer_z.begin(), tower_layer_z.end(), [z](double t) { return std::abs(z - t) < 0.002; })) {
            if (off_layer++ < 10)
                off_layer_z << z << " ";
        }
    INFO("tower extrusions off the tower layers, first Z values: " << off_layer_z.str());
    CHECK(off_layer == 0);
}

// ---- A mixed filament's nozzle in validation and flows (owner hand test on #937) -------------------------

namespace {

// The owner's H3C plate in small: one extruder with a rack 0.4 / 0.8 / 0.8 / 0.4, filament 2 and 3 pinned to the
// given slots, the mixed filament 2 + 3 at 30 % (filament 5), and a cube assigned to it. A mm width is set for the
// plate's 0.4 nozzle and scaled to the size of the nozzle that prints it (per-nozzle process P6).
const PrintObject *apply_rack_mixed_cube(Print &print, Model &model, const std::vector<int> &slot_pins, bool ratio,
                                         const char *inner_wall_width)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(4);
    const std::vector<std::string> colours { "#FF0000", "#00FF00", "#0000FF", "#FFFF00" };
    config.option<ConfigOptionStrings>("filament_colour", true)->values                = colours;
    config.option<ConfigOptionFloats>("nozzle_diameter", true)->values                  = { 0.4 };
    config.set_key_value("extruder_max_nozzle_count", new ConfigOptionIntsNullable({ 4 }));
    config.option<ConfigOptionStrings>("extruder_rack_nozzle_diameter", true)->values = { "0.4,0.8,0.8,0.4" };
    config.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values          = slot_pins;
    config.set_deserialize_strict({
        { "enable_prime_tower", "0" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "inner_wall_line_width", inner_wall_width },
        { "enable_mixed_color_sublayer", ratio ? "1" : "0" },
    });
    MixedFilamentManager mgr;
    mgr.add_custom_filament(2, 3, 30, colours);
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));

    ModelObject *object = model.add_object();
    object->name        = "mixed_cube";
    object->add_volume(TriangleMesh(its_make_cube(10., 10., 3.)));
    object->volumes.front()->config.set("extruder", 5);
    object->add_instance();
    object->ensure_on_bed();
    print.apply(model, config);
    REQUIRE(!print.objects().empty());
    return print.objects().front();
}

// The nozzle the region of filament 5 sizes its walls with.
double mixed_region_wall_nozzle(const PrintObject &object)
{
    for (const PrintRegion &region : object.all_regions())
        if (region.config().wall_filament.value == 5)
            return region.flow(object, frPerimeter, 0.2, false).nozzle_diameter();
    return 0.;
}

} // namespace

TEST_CASE("Mixed sublayer: a mixed filament's line widths are checked against its components' nozzle", "[MixedSublayer][Nozzle][Slice]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    SECTION("components on the 0.8 slots: the inner wall is sized for and checked against the 0.8 nozzle")
    {
        Print              print;
        Model              model;
        const PrintObject *object = apply_rack_mixed_cube(print, model, { 0, 2, 3, 0 }, false, "0.41");
        const StringObjectException err = print.validate();
        INFO(err.string);
        CHECK(err.string.find("Line width") == std::string::npos);
        CHECK(err.string.find("too wide") == std::string::npos);
        CHECK_THAT(mixed_region_wall_nozzle(*object), WithinAbs(0.8, 1e-6));
        // 0.41 mm for the 0.4 nozzle is 0.82 mm on the 0.8 one: the owner's width, accepted.
        for (const PrintRegion &region : object->all_regions())
            if (region.config().wall_filament.value == 5)
                CHECK_THAT(region.flow(*object, frPerimeter, 0.2, false).width(), WithinAbs(0.82, 0.011));
    }
    SECTION("components on the 0.4 slots: the width error names the real nozzle and jumps to the components' tool")
    {
        Print print;
        Model model;
        apply_rack_mixed_cube(print, model, { 0, 1, 4, 0 }, false, "0.82");
        const StringObjectException err = print.validate();
        INFO(err.string << " | " << err.opt_key);
        REQUIRE(!err.string.empty());
        CHECK((err.string.find("0.4") != std::string::npos));
        CHECK(err.opt_key.rfind("inner_wall_line_width", 0) == 0);
        if (const size_t at = err.opt_key.find('@'); at != std::string::npos)
            CHECK(err.opt_key.substr(at + 1) == nozzle_filament_tool_id(print.config(), 2));
    }
    SECTION("components on different diameters, Ratio: refused by the same-diameter rule, no crash")
    {
        Print print;
        Model model;
        apply_rack_mixed_cube(print, model, { 0, 2, 4, 0 }, true, "0.41");
        const StringObjectException err = print.validate();
        INFO(err.string);
        // The cube is assigned whole, so the Ratio row may not be "used" by paint; either the D8 error or the width
        // check against the finest component's nozzle refuses the plate.
        CHECK(!err.string.empty());
    }
}

// ---- A Type1 (Bambu) prime tower with Local-Z passes and a plain colour on one layer (owner hand test on #937) --

namespace {

// A 20 x 20 x 3 mm box split at x = 10 (no T-junctions), outward facing.
indexed_triangle_set split_box_20x20x3()
{
    indexed_triangle_set its;
    auto vid = [&its](float x, float y, float z) {
        for (size_t i = 0; i < its.vertices.size(); ++i)
            if (its.vertices[i] == Vec3f(x, y, z))
                return int(i);
        its.vertices.emplace_back(x, y, z);
        return int(its.vertices.size() - 1);
    };
    std::vector<std::array<int, 4>> quads;
    for (float x0 : { 0.f, 10.f }) {
        const float x1 = x0 + 10.f;
        quads.push_back({ vid(x0, 0.f, 0.f), vid(x1, 0.f, 0.f), vid(x1, 20.f, 0.f), vid(x0, 20.f, 0.f) });
        quads.push_back({ vid(x0, 0.f, 3.f), vid(x1, 0.f, 3.f), vid(x1, 20.f, 3.f), vid(x0, 20.f, 3.f) });
        quads.push_back({ vid(x0, 0.f, 0.f), vid(x1, 0.f, 0.f), vid(x1, 0.f, 3.f), vid(x0, 0.f, 3.f) });
        quads.push_back({ vid(x0, 20.f, 0.f), vid(x1, 20.f, 0.f), vid(x1, 20.f, 3.f), vid(x0, 20.f, 3.f) });
    }
    quads.push_back({ vid(0.f, 0.f, 0.f), vid(0.f, 20.f, 0.f), vid(0.f, 20.f, 3.f), vid(0.f, 0.f, 3.f) });
    quads.push_back({ vid(20.f, 0.f, 0.f), vid(20.f, 20.f, 0.f), vid(20.f, 20.f, 3.f), vid(20.f, 0.f, 3.f) });
    const Vec3f centre(10.f, 10.f, 1.5f);
    for (const std::array<int, 4> &q : quads)
        for (const stl_triangle_vertex_indices &tri :
             { stl_triangle_vertex_indices(q[0], q[1], q[2]), stl_triangle_vertex_indices(q[0], q[2], q[3]) }) {
            const Vec3f a = its.vertices[tri[0]], b = its.vertices[tri[1]], c = its.vertices[tri[2]];
            const Vec3f n = (b - a).cross(c - a);
            its.indices.emplace_back(n.dot((a + b + c) / 3.f - centre) < 0.f ? stl_triangle_vertex_indices(tri[0], tri[2], tri[1]) : tri);
        }
    return its;
}

// Three filaments, the mixed row 2 + 3 at 50 % (filament 4), a Bambu (Type1) prime tower: either three heads (filament 1
// on a 0.4, filaments 2 and 3 on 0.8 nozzles, H2C / H3C-like) or one shared nozzle (X1C-like).
// The split box has its -X half painted with filament 1 and its +X half with the mixed row, so every layer prints
// the plain colour and the mixed row's passes.
std::string slice_type1_tower_mixed_and_plain(Print &print, Model &model, bool shared_nozzle, MixedSublayerMethod method,
                                              const std::string &categories = "0,0,0")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(shared_nozzle ? 1 : 3);
    config.set_num_filaments(3);
    const std::vector<std::string> colours { "#FF0000", "#00FF00", "#0000FF" };
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75, 1.75 };
    config.option<ConfigOptionStrings>("filament_colour")->values  = colours;
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = shared_nozzle ? std::vector<double>{ 0.4 } : std::vector<double>{ 0.4, 0.8, 0.8 };
    config.option<ConfigOptionFloats>("wipe_tower_x")->values      = { 15. };
    config.option<ConfigOptionFloats>("wipe_tower_y")->values      = { 15. };
    config.set_deserialize_strict({
        { "filament_map", shared_nozzle ? "1,1,1" : "1,2,3" },
        { "single_extruder_multi_material", shared_nozzle ? "1" : "0" },
        { "enable_prime_tower", "1" },
        { "wipe_tower_type", "type1" },
        { "prime_tower_width", "35" },
        { "enable_support", "0" },
        { "enable_arc_fitting", "0" },
        { "wall_generator", "classic" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "machine_start_gcode", "" },
        { "change_filament_gcode", "T{next_extruder}" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "min_layer_height", shared_nozzle ? "0.04" : "0.04,0.04,0.04" },
        { "use_relative_e_distances", "1" },
        { "enable_mixed_color_sublayer", "0" },
        { "dithering_local_z_mode", "0" },
        // Orca #10780 block tower: one band per adhesiveness category (review S4, #1052).
        { "filament_adhesiveness_category", categories },
    });
    MixedFilamentManager mgr;
    mgr.add_custom_filament(2, 3, 50, colours);
    REQUIRE(mgr.mixed_filaments().size() == 1);
    mgr.mixed_filaments()[0].sublayer_method = int(method);
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));

    ModelObject *object = model.add_object();
    object->name        = "half_mixed";
    ModelVolume *v      = object->add_volume(TriangleMesh(split_box_20x20x3()));
    v->config.set("extruder", 1);
    TriangleSelector            selector(v->mesh());
    const indexed_triangle_set &its = v->mesh().its;
    for (int f = 0; f < int(its.indices.size()); ++f) {
        const stl_triangle_vertex_indices &tri = its.indices[size_t(f)];
        const float cx = (its.vertices[tri[0]].x() + its.vertices[tri[1]].x() + its.vertices[tri[2]].x()) / 3.f;
        selector.set_facet(f, EnforcerBlockerType(cx < 10.f ? 1 : 4));
    }
    REQUIRE(v->mmu_segmentation_facets.set(selector));
    object->add_instance()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    // A second apply, as the wipe tower tests do: the first one can still see one filament and drop the tower.
    print.apply(model, config);
    print.apply(model, config);
    print.is_BBL_printer() = true;
    print.set_status_silent();
    return Test::gcode(print);
}

} // namespace

TEST_CASE("Mixed sublayer: Local-Z passes next to a plain colour on a Type1 tower", "[MixedSublayer][Slice][WipeTower][P3]")
{
    // Owner hand test (H3C, 0.4 + 0.8): a Subdivide mix of the two 0.8 filaments on part of a cube and filament 1
    // painted on the rest threw "WipeTowerIntegration::append_tcr unexpected toolchange" (requested 0, expected 1):
    // the Bambu tower planned the layer from the filament it began with, while the export started its tower changes
    // from the filament the last pass left loaded. The tower now plans from there too; Ratio rows and a shared
    // nozzle (X1C-like, which threw the same way) take the same path.
    const MixsubAutoGenerateOff auto_generate_off;
    const bool                shared_nozzle = GENERATE(false, true);
    const MixedSublayerMethod method  = GENERATE(MixedSublayerMethod::Subdivide, MixedSublayerMethod::Ratio);
    // One block, or the plain colour (PLA) and the mixed pair (PETG) in two bands of the block tower (#1052 review S4).
    const std::string categories = GENERATE(as<std::string>{}, "0,0,0", "100,300,300");
    CAPTURE(shared_nozzle, int(method), categories);

    Print       print;
    Model       model;
    std::string gcode;
    std::string error;
    try {
        gcode = slice_type1_tower_mixed_and_plain(print, model, shared_nozzle, method, categories);
    } catch (const std::exception &ex) {
        error = ex.what();
    }
    if (!error.empty()) {
        // What the tower planned against what the passes print, for the first layers.
        std::ostringstream diag;
        diag << error << "\nfirst_extruder=" << print.wipe_tower_data().tool_ordering.first_extruder();
        size_t n = 0;
        for (const LayerTools &lt : print.wipe_tower_data().tool_ordering.layer_tools()) {
            if (n++ >= 3)
                break;
            diag << "\nlayer z=" << lt.print_z << " tower=" << lt.has_wipe_tower << " extruders=";
            for (unsigned int e : lt.extruders)
                diag << e << ' ';
        }
        for (size_t l = 0; l < std::min<size_t>(3, print.wipe_tower_data().tool_changes.size()); ++l) {
            diag << "\ntower layer " << l << ":";
            for (const WipeTower::ToolChangeResult &tcr : print.wipe_tower_data().tool_changes[l])
                diag << ' ' << tcr.initial_tool << "->" << tcr.new_tool;
        }
        if (!print.objects().empty())
            for (const SubLayerPlan &plan : print.objects().front()->local_z_sublayer_plan()) {
                if (plan.layer_id > 1)
                    break;
                diag << "\npass layer=" << plan.layer_id << " z=" << plan.print_z << " split=" << plan.split_interval << " ratio=" << plan.ratio_pass
                     << " extruders=";
                for (size_t e = 0; e < plan.painted_masks_by_extruder.size(); ++e)
                    if (!plan.painted_masks_by_extruder[e].empty())
                        diag << e << ' ';
            }
        FAIL(diag.str());
    }
    REQUIRE(!gcode.empty());
    REQUIRE(print.has_wipe_tower());
    REQUIRE(print.wipe_tower_type() == WipeTowerType::Type1);
    const PrintObject *object = print.objects().front();
    const std::vector<SubLayerPlan> &plans = object->local_z_sublayer_plan();
    REQUIRE(!plans.empty());
    const bool want_ratio = method == MixedSublayerMethod::Ratio;
    CHECK(std::any_of(plans.begin(), plans.end(), [want_ratio](const SubLayerPlan &plan) { return plan.ratio_pass == want_ratio; }));

    // All three filaments print, and the writer never needs its fallback switch back to the tower's filament after
    // the passes (a tool change between the last pass extrusion and the end-of-passes marker): the tower's plan
    // starts where the passes end.
    std::set<int>      printing_tools;
    size_t             fallback_switches = 0, pass_blocks = 0;
    bool               in_passes = false, change_after_pass = false;
    int                tool = -1;
    std::istringstream in(gcode);
    std::string        line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind("; local-z phase-b path passes begin", 0) == 0) {
            in_passes         = true;
            change_after_pass = false;
            ++pass_blocks;
        } else if (line.rfind("; local-z phase-b path passes end", 0) == 0) {
            if (in_passes && change_after_pass)
                ++fallback_switches;
            in_passes = false;
        } else if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
            tool = std::atoi(line.c_str() + 1);
            if (in_passes)
                change_after_pass = true;
        } else if (line.rfind("G1 ", 0) == 0 && line.find(" E") != std::string::npos &&
                   (line.find(" X") != std::string::npos || line.find(" Y") != std::string::npos) &&
                   std::atof(line.c_str() + line.find(" E") + 2) > 0.) {
            if (tool >= 0)
                printing_tools.insert(tool);
            if (in_passes)
                change_after_pass = false;
        }
    }
    CHECK(pass_blocks > 0);
    CHECK(printing_tools.count(0) == 1);
    CHECK(printing_tools.count(1) == 1);
    CHECK(printing_tools.count(2) == 1);
    CHECK(fallback_switches == 0);
    // The tower visits of a layer follow each other: each starts with the filament the one before left loaded.
    for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes)
        for (size_t i = 1; i < layer.size(); ++i)
            CHECK(layer[i].initial_tool == layer[i - 1].new_tool);
}

// Mixed Z gradient on whole layers (fix/mixed-z-gradient): an unpainted part on a two-component gradient row
// prints each layer with one component, A's share ramping from gradient_start at its bottom to gradient_end at
// its top, on each part's own height. Collect_extruders, the wipe planner and the G-code agree on every layer.
namespace {

// Per object (by X) and per layer: the extruded E of each tool on the objects (the tower and anything else are left out).
using MixgradLayers = std::vector<std::map<int, double>>;
std::vector<MixgradLayers> mixgrad_object_layers(const std::string &gcode, const std::vector<double> &object_x)
{
    std::vector<MixgradLayers> out(object_x.size());
    const std::string layer_tag = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change);
    int                layer = -1;
    int                tool  = -1;
    std::istringstream in(gcode);
    std::string        line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(layer_tag, 0) == 0) {
            ++layer;
            continue;
        }
        if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
            tool = std::atoi(line.c_str() + 1);
            continue;
        }
        if (layer < 0 || tool < 0 || line.rfind("G1 ", 0) != 0)
            continue;
        const size_t xpos = line.find(" X");
        const size_t epos = line.find(" E");
        if (xpos == std::string::npos || epos == std::string::npos)
            continue;
        const double x = std::atof(line.c_str() + xpos + 2);
        const double e = std::atof(line.c_str() + epos + 2);
        if (e <= 0.)
            continue;
        for (size_t o = 0; o < object_x.size(); ++o)
            if (std::abs(x - object_x[o]) <= 8.) {
                if (out[o].size() <= size_t(layer))
                    out[o].resize(size_t(layer) + 1);
                out[o][size_t(layer)][tool] += e;
            }
    }
    return out;
}

// How slice_gradient_cubes slices: the mixed color sublayer key, the prime tower ("" none, "type1" or "type2"),
// the layer height and the nozzles' minimum layer height (the Ratio thin-pass floor).
struct MixgradOptions
{
    bool        sublayer { false };
    std::string tower;
    double      layer_height { 0.2 };
    double      min_layer_height { 0.04 };
    float       start { 0.8f };
    float       end { 0.2f };
};

// A 20 mm and a 10 mm unpainted cube on mixed filament 3 (A = 1, B = 2), 0.2 mm layers unless told otherwise.
std::string slice_gradient_cubes(Print &print, Model &model, bool gradient, const MixgradOptions &opt)
{
    const bool         tower  = !opt.tower.empty();
    DynamicPrintConfig config = mixed_sublayer_config(opt.sublayer, false);
    config.option<ConfigOptionFloats>("min_layer_height")->values = { opt.min_layer_height, opt.min_layer_height };
    config.set_deserialize_strict({ { "layer_height", std::to_string(opt.layer_height) } });
    if (opt.tower == "type1")
        config.set_deserialize_strict({ { "wipe_tower_type", "type1" }, { "filament_map", "1,2" }, { "prime_tower_width", "35" } });
    else if (opt.tower == "type2")
        config.set_deserialize_strict({ { "wipe_tower_type", "type2" } });
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, { "#FF0000", "#0000FF" });
    MixedFilament &row   = mgr.mixed_filaments().back();
    row.gradient_enabled = gradient;
    row.gradient_start   = opt.start;
    row.gradient_end     = opt.end;
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    config.option<ConfigOptionBool>("enable_prime_tower")->value = tower;
    config.set_deserialize_strict({
        { "wipe_tower_x", "15" },
        { "wipe_tower_y", "15" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
    });
    double x = 100.;
    for (double height : { 20., 10. }) {
        ModelObject *object = model.add_object();
        object->name        = "gradient_cube";
        ModelVolume *v      = object->add_volume(TriangleMesh(its_make_cube(10., 10., height)));
        v->config.set("extruder", 3);
        object->add_instance()->set_offset(Vec3d(x, 100., 0.));
        object->ensure_on_bed();
        x += 30.;
    }
    print.apply(model, config);
    print.apply(model, config);
    if (opt.tower == "type1")
        print.is_BBL_printer() = true;
    print.set_status_silent();
    const std::string gcode = Test::gcode(print);
    REQUIRE(print.has_wipe_tower() == tower);
    if (opt.tower == "type1")
        REQUIRE(print.wipe_tower_type() == WipeTowerType::Type1);
    else if (opt.tower == "type2")
        REQUIRE(print.wipe_tower_type() == WipeTowerType::Type2);
    return gcode;
}

// Share of tool 0's extrusion over each band of `band` layers (passes of both tools may share a layer).
std::vector<double> mixgrad_band_e_shares(const MixgradLayers &layers, size_t band)
{
    std::vector<double> shares;
    for (size_t first = 0; first + band <= layers.size(); first += band) {
        double e0 = 0., e = 0.;
        for (size_t i = first; i < first + band; ++i)
            for (const auto &[tool, extruded] : layers[i]) {
                e += extruded;
                if (tool == 0)
                    e0 += extruded;
            }
        shares.push_back(e > 0. ? e0 / e : -1.);
    }
    return shares;
}

// The ramp's share of component A at the i-th of n layers.
double mixgrad_target_a(const MixgradOptions &opt, size_t i, size_t n)
{
    return double(opt.start) + (double(opt.end) - double(opt.start)) * (2. * double(i) + 1.) / (2. * double(n));
}

// Per layer of `object`'s plan: the height each component (index 0 = A = filament 1) prints, and the pass count.
struct MixgradPlanLayer
{
    double h[2] { 0., 0. };
    size_t passes { 0 };
    double base_height { 0. };
    bool   split { false };
};
std::vector<MixgradPlanLayer> mixgrad_plan_layers(const PrintObject &object)
{
    std::vector<MixgradPlanLayer> out(object.layer_count());
    const auto &plans = object.local_z_sublayer_plan();
    for (const LocalZInterval &interval : object.local_z_intervals()) {
        if (interval.layer_id >= out.size())
            continue;
        MixgradPlanLayer &layer = out[interval.layer_id];
        layer.base_height       = interval.base_height;
        layer.split             = local_z_interval_has_passes(interval, plans);
        if (!layer.split)
            continue;
        for (size_t i = interval.first_sublayer_idx; i < interval.first_sublayer_idx + interval.sublayer_count && i < plans.size(); ++i) {
            const SubLayerPlan &plan = plans[i];
            for (size_t e = 0; e < plan.painted_masks_by_extruder.size() && e < 2; ++e)
                if (!plan.painted_masks_by_extruder[e].empty()) {
                    layer.h[e] += plan.flow_height;
                    ++layer.passes;
                }
        }
    }
    return out;
}

// Share of tool 0 over each band of `band` layers; every layer must print with exactly one tool.
std::vector<double> mixgrad_band_shares(const MixgradLayers &layers, size_t band)
{
    std::vector<double> shares;
    for (size_t first = 0; first + band <= layers.size(); first += band) {
        size_t t0 = 0;
        for (size_t i = first; i < first + band; ++i) {
            INFO("layer " << i);
            REQUIRE(layers[i].size() == 1);
            if (layers[i].begin()->first == 0)
                ++t0;
        }
        shares.push_back(double(t0) / double(band));
    }
    return shares;
}

} // namespace

TEST_CASE("Mixed Z gradient: an unpainted part ramps from start to end over its own height", "[MixedSublayer][Slice][ZGradient]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    // The mixed color sublayer key is off: whole-layer picks (with the key on, see the Ratio gradient cases below).
    const bool tower = GENERATE(false, true);
    INFO("prime tower " << tower);
    Print       print;
    Model       model;
    MixgradOptions opt;
    opt.tower = tower ? "default" : "";
    // The cubes' centres: 105 and 135 mm.
    const std::vector<MixgradLayers> objects = mixgrad_object_layers(slice_gradient_cubes(print, model, true, opt), { 105., 135. });
    REQUIRE(objects[0].size() == 100);
    REQUIRE(objects[1].size() == 50);
    for (const PrintObject *object : print.objects())
        CHECK(object->local_z_intervals().empty());

    const std::vector<double> tall = mixgrad_band_shares(objects[0], 20);
    REQUIRE(tall.size() == 5);
    for (size_t k = 0; k < tall.size(); ++k)
        CHECK(std::abs(tall[k] - (0.8 - 0.6 * (double(k) + 0.5) / 5.)) <= 0.06);
    const std::vector<double> shorter = mixgrad_band_shares(objects[1], 10);
    REQUIRE(shorter.size() == 5);
    for (size_t k = 0; k < shorter.size(); ++k)
        CHECK(std::abs(shorter[k] - (0.8 - 0.6 * (double(k) + 0.5) / 5.)) <= 0.11);

    if (tower)
        for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes)
            for (size_t i = 1; i < layer.size(); ++i)
                CHECK(layer[i].initial_tool == layer[i - 1].new_tool);
}

TEST_CASE("Mixed Z gradient: a row without the gradient still alternates layers", "[MixedSublayer][Slice][ZGradient]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    Print       print;
    Model       model;
    const std::vector<MixgradLayers> objects = mixgrad_object_layers(slice_gradient_cubes(print, model, false, MixgradOptions{}), { 105., 135. });
    REQUIRE(objects[0].size() == 100);
    for (double share : mixgrad_band_shares(objects[0], 20))
        CHECK(std::abs(share - 0.5) <= 0.06);
}

// Mixed Z gradient with the mixed color sublayer on (owner 2026-12-08, Bambu Studio 2.9.1's Mixed color sublayer):
// an unpainted part on a gradient row prints every layer above the first as an A and a B pass whose heights follow
// the Z ramp, "Full domain" off. The first layer is never split and prints the start component.
// The thin-pass floor of a 0.4 nozzle is 0.08 mm (D5: 0.2 x nozzle, or the minimum layer height if higher), so at
// 0.2 mm layers both passes fit only while each share is 40 % or more: the ramp here runs 58 % to 42 %.
TEST_CASE("Mixed Z gradient: with the mixed color sublayer every layer splits into ramped passes", "[MixedSublayer][Slice][ZGradient]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    const std::string tower = GENERATE(as<std::string>{}, "", "type1", "type2");
    INFO("prime tower '" << tower << "'");
    Print          print;
    Model          model;
    MixgradOptions opt;
    opt.sublayer = true;
    opt.tower    = tower;
    opt.start    = 0.58f;
    opt.end      = 0.42f;
    const std::vector<MixgradLayers> objects = mixgrad_object_layers(slice_gradient_cubes(print, model, true, opt), { 105., 135. });
    REQUIRE(print.objects().size() == 2);

    for (size_t o = 0; o < 2; ++o) {
        INFO("object " << o);
        const PrintObject &object = *print.objects()[o];
        REQUIRE(!object.local_z_intervals().empty());
        const std::vector<MixgradPlanLayer> plan = mixgrad_plan_layers(object);
        const size_t n = plan.size();
        REQUIRE(n == (o == 0 ? 100u : 50u));
        CHECK_FALSE(plan[0].split);
        for (size_t i = 1; i < n; ++i) {
            INFO("layer " << i);
            REQUIRE(plan[i].split);
            CHECK(plan[i].passes == 2);
            CHECK_THAT(plan[i].h[0] + plan[i].h[1], WithinAbs(plan[i].base_height, 1e-6));
            CHECK_THAT(plan[i].h[0] / plan[i].base_height, WithinAbs(mixgrad_target_a(opt, i, n), 0.005));
        }

        // The G-code: the first layer prints A alone; each band's extrusion follows the ramp. The first layer is
        // left out of the bands: it is unsplit and, solid and wider, outweighs the layers above it.
        REQUIRE(objects[o].size() == n);
        REQUIRE(objects[o][0].size() == 1);
        CHECK(objects[o][0].begin()->first == 0);
        MixgradLayers above_first = objects[o];
        above_first[0].clear();
        const size_t              band   = n / 5;
        const std::vector<double> shares = mixgrad_band_e_shares(above_first, band);
        REQUIRE(shares.size() == 5);
        for (size_t k = 0; k < shares.size(); ++k) {
            double target = 0.;
            for (size_t i = std::max<size_t>(1, k * band); i < (k + 1) * band; ++i)
                target += mixgrad_target_a(opt, i, n);
            target /= double((k + 1) * band - std::max<size_t>(1, k * band));
            INFO("band " << k);
            CHECK_THAT(shares[k], WithinAbs(target, 0.04));
        }
    }

    if (!tower.empty())
        for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes)
            for (size_t i = 1; i < layer.size(); ++i)
                CHECK(layer[i].initial_tool == layer[i - 1].new_tool);
}

// A pass thinner than its floor is never printed (D5: 0.2 x nozzle, or the minimum layer height if higher; 0.08 mm
// on a 0.4 nozzle). At 0.12 mm layers two passes never fit, so the object keeps the whole-layer picks: the same
// G-code tool sequence as with the key off, one tool per layer, and no plan (owner's mixtest.3mf is such a case).
TEST_CASE("Mixed Z gradient: a ramp no layer can split keeps the whole-layer picks", "[MixedSublayer][Slice][ZGradient]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    auto tool_sequence = [](const std::string &gcode) {
        std::string        seq;
        std::istringstream in(gcode);
        std::string        line;
        while (std::getline(in, line))
            if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1])))
                seq += line.substr(0, 2);
        return seq;
    };
    MixgradOptions opt;
    opt.tower            = "type2";
    opt.layer_height     = 0.12;
    opt.min_layer_height = 0.08;
    Print             print_off;
    Model             model_off;
    const std::string gcode_off = slice_gradient_cubes(print_off, model_off, true, opt);
    opt.sublayer = true;
    Print             print;
    Model             model;
    const std::string gcode = slice_gradient_cubes(print, model, true, opt);
    for (const PrintObject *object : print.objects())
        CHECK(object->local_z_intervals().empty());
    CHECK(tool_sequence(gcode) == tool_sequence(gcode_off));
    const std::vector<MixgradLayers> objects = mixgrad_object_layers(gcode, { 105., 135. });
    REQUIRE(objects[0].size() > 100);
    const size_t              band   = objects[0].size() / 5;
    const std::vector<double> shares = mixgrad_band_shares(objects[0], band);
    for (size_t k = 0; k < shares.size(); ++k) {
        double target = 0.;
        for (size_t i = k * band; i < (k + 1) * band; ++i)
            target += mixgrad_target_a(opt, i, objects[0].size());
        INFO("band " << k);
        CHECK_THAT(shares[k], WithinAbs(target / double(band), 0.06));
    }
}

// A ramp only part of which fits two passes over the floor (0.8 -> 0.2 at 0.2 mm layers, 0.08 mm floor: both passes
// fit while each share is 40 % or more) is planned. Elsewhere the minor component's pass is skipped while under the
// floor and its share carried over until it reaches the floor (the planner's D5 rule), so no pass is ever thinner
// than 0.08 mm and those layers alternate one component / two passes. The bands follow the ramp either way.
TEST_CASE("Mixed Z gradient: sublayer layers under the thin-pass floor print one component", "[MixedSublayer][Slice][ZGradient]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    // The one-component layers are filed under their one filament with a tower too (local_z_ratio_single_extruder):
    // the tower's tool changes must still chain.
    const std::string tower = GENERATE(as<std::string>{}, "", "type1", "type2");
    INFO("prime tower '" << tower << "'");
    Print          print;
    Model          model;
    MixgradOptions opt;
    opt.sublayer = true;
    opt.tower    = tower;
    const std::vector<MixgradLayers> objects = mixgrad_object_layers(slice_gradient_cubes(print, model, true, opt), { 105., 135. });
    const PrintObject &object = *print.objects().front();
    REQUIRE(!object.local_z_intervals().empty());
    const std::vector<MixgradPlanLayer> plan = mixgrad_plan_layers(object);
    const size_t n = plan.size();
    REQUIRE(n == 100);
    REQUIRE(objects[0].size() == n);
    size_t two_pass = 0, one_pass = 0;
    for (size_t i = 1; i < n; ++i) {
        INFO("layer " << i);
        REQUIRE(plan[i].split);
        CHECK(plan[i].passes <= 2);
        for (double h : plan[i].h)
            CHECK((h == 0. || h >= 0.08 - 1e-6));
        // The G-code prints the components the plan names.
        CHECK(objects[0][i].size() == plan[i].passes);
        (plan[i].passes >= 2 ? two_pass : one_pass) += 1;
    }
    CHECK(two_pass > 20);
    CHECK(one_pass > 15);
    const size_t band = n / 5;
    for (size_t k = 0; k < 5; ++k) {
        double a = 0., h = 0., target = 0.;
        for (size_t i = std::max<size_t>(1, k * band); i < (k + 1) * band; ++i) {
            a += plan[i].h[0];
            h += plan[i].h[0] + plan[i].h[1];
            target += mixgrad_target_a(opt, i, n) * plan[i].base_height;
        }
        INFO("band " << k);
        REQUIRE(h > 0.);
        CHECK_THAT(a / h, WithinAbs(target / h, 0.05));
    }

    if (!tower.empty())
        for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes)
            for (size_t i = 1; i < layer.size(); ++i)
                CHECK(layer[i].initial_tool == layer[i - 1].new_tool);
}

// The sublayer passes are for gradient rows only: an unpainted part on a plain (non-gradient) Ratio row keeps
// its whole-layer alternation and no plan, as before.
TEST_CASE("Mixed Z gradient: the sublayer key leaves an unpainted non-gradient row on whole layers", "[MixedSublayer][Slice][ZGradient]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    Print          print;
    Model          model;
    MixgradOptions opt;
    opt.sublayer = true;
    const std::vector<MixgradLayers> objects = mixgrad_object_layers(slice_gradient_cubes(print, model, false, opt), { 105., 135. });
    for (const PrintObject *object : print.objects())
        CHECK(object->local_z_intervals().empty());
    REQUIRE(objects[0].size() == 100);
    for (double share : mixgrad_band_shares(objects[0], 20))
        CHECK(std::abs(share - 0.5) <= 0.06);
}

// Multi-colour gradient (colour stops, port of the gradient stops patch): an unpainted 20 mm cube on a 3-stop row
// (1 held over 0-20 %, 2 over 40-60 %, 3 over 80-100 %) prints through the Ratio plan with the mixed color sublayer
// key off, too. Inside each hold only that colour prints, the colours never come back once their range is over (no
// stray layer from a 0 % component's carry), and with a tower the tower's tool changes chain.
TEST_CASE("Mixed Z gradient: a 3-colour gradient on an unpainted part prints its stops in order", "[MixedSublayer][Slice][ZGradient][GradientStops]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    const std::string tower = GENERATE(as<std::string>{}, "", "type1", "type2");
    INFO("prime tower '" << tower << "'");
    DynamicPrintConfig config = mixed_sublayer_config(false, false, { 0.4, 0.4, 0.4 });
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75, 1.75 };
    config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FF0000", "#00FF00", "#0000FF" };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4, 0.4 };
    config.option<ConfigOptionFloats>("min_layer_height")->values  = { 0.04, 0.04, 0.04 };
    if (tower == "type1")
        config.set_deserialize_strict({ { "wipe_tower_type", "type1" }, { "filament_map", "1,2,3" }, { "prime_tower_width", "35" } });
    else if (tower == "type2")
        config.set_deserialize_strict({ { "wipe_tower_type", "type2" } });
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, { "#FF0000", "#00FF00", "#0000FF" });
    MixedFilament &row      = mgr.mixed_filaments().back();
    row.gradient_enabled    = true;
    row.gradient_stops      = { { 1, 0.f, 0.2f }, { 2, 0.4f, 0.6f }, { 3, 0.8f, 1.f } };
    row.gradient_stop_curves = { {}, {} };
    row.sublayer_method     = 3;
    const std::string definitions = mgr.serialize_custom_entries();
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));
    config.option<ConfigOptionBool>("enable_prime_tower")->value = !tower.empty();
    config.set_deserialize_strict({
        { "wipe_tower_x", "15" },
        { "wipe_tower_y", "15" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
    });
    Print        print;
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "gradient_stops_cube";
    ModelVolume *v      = object->add_volume(TriangleMesh(its_make_cube(10., 10., 20.)));
    v->config.set("extruder", 4); // the mixed row after 3 physical filaments
    object->add_instance()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    print.apply(model, config);
    print.apply(model, config);
    if (tower == "type1")
        print.is_BBL_printer() = true;
    print.set_status_silent();
    {
        // The loaded row is still a 3-stop Ratio row.
        const MixedFilament *mf = print.mixed_filament_manager().mixed_filament_from_id(4, 3);
        REQUIRE(mf != nullptr);
        REQUIRE(mf->has_gradient_stops());
    }
    const std::string gcode = Test::gcode(print);
    REQUIRE(print.has_wipe_tower() == !tower.empty());
    if (tower == "type1")
        REQUIRE(print.wipe_tower_type() == WipeTowerType::Type1);
    else if (tower == "type2")
        REQUIRE(print.wipe_tower_type() == WipeTowerType::Type2);
    REQUIRE(!print.objects().front()->local_z_intervals().empty());

    const MixgradLayers layers = mixgrad_object_layers(gcode, { 105. }).front();
    REQUIRE(layers.size() == 100);
    for (size_t i = 0; i < layers.size(); ++i) {
        const double t = (2. * double(i) + 1.) / 200.;
        INFO("layer " << i << " t " << t);
        REQUIRE(!layers[i].empty());
        auto prints = [&layers, i](int tool) { return layers[i].count(tool) != 0; };
        if (t < 0.2) {
            CHECK(layers[i].size() == 1);
            CHECK(prints(0));
        } else if (t > 0.4 && t < 0.6) {
            CHECK(layers[i].size() == 1);
            CHECK(prints(1));
        } else if (t > 0.8) {
            CHECK(layers[i].size() == 1);
            CHECK(prints(2));
        }
        if (t > 0.4)
            CHECK_FALSE(prints(0)); // colour 1 is done once colour 2 is held
        if (t < 0.6)
            CHECK_FALSE(prints(2)); // colour 3 does not start before colour 2's hold ends
    }

    if (!tower.empty())
        for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes)
            for (size_t i = 1; i < layer.size(); ++i)
                CHECK(layer[i].initial_tool == layer[i - 1].new_tool);
}

// Support filament matching names the support after the walls it touches, and an unpainted part on a mixed row has
// the row's virtual id as its filament. The pass handed that id on as a tool: ToolOrdering scheduled it and GCode
// switched to it, past the end of the per-filament tables (owner's 3-stop file: heap corruption, the app crashed
// after "Detect overhangs for auto-lift"). Every support layer must name physical filaments only.
TEST_CASE("Mixed Z gradient: support filament matching on a mixed-row part prints its support in physical filaments",
          "[MixedSublayer][Slice][ZGradient][GradientStops][SupportFilamentMatching]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    const bool        stops    = GENERATE(true, false);
    const bool        sublayer = GENERATE(true, false);
    const std::string tower    = GENERATE(as<std::string>{}, "", "type2");
    INFO("stops " << stops << " sublayer key " << sublayer << " prime tower '" << tower << "'");
    DynamicPrintConfig config = mixed_sublayer_config(sublayer, false, { 0.4, 0.4, 0.4 });
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75, 1.75 };
    config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FFFFFF", "#000000", "#9B9EA0" };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4, 0.4 };
    config.option<ConfigOptionFloats>("min_layer_height")->values  = { 0.04, 0.04, 0.04 };
    if (tower == "type2")
        config.set_deserialize_strict({ { "wipe_tower_type", "type2" } });
    // The owner's row: 3 stops with holds, a 0.8 -> 0.2 transition curve, Ratio passes. The plain row is the
    // same filaments as an ordinary 50/50 mix.
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, { "#FFFFFF", "#000000", "#9B9EA0" });
    MixedFilament &row = mgr.mixed_filaments().back();
    if (stops) {
        row.gradient_enabled     = true;
        row.gradient_stops       = { { 1, 0.f, 0.05f }, { 2, 0.45f, 0.55f }, { 3, 0.95f, 1.f } };
        row.gradient_stop_curves = { { { 0.f, 0.8f }, { 1.f, 0.2f } }, {} };
        row.sublayer_method      = 3;
    }
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    config.option<ConfigOptionBool>("enable_prime_tower")->value = !tower.empty();
    config.set_deserialize_strict({
        { "layer_height", "0.12" },
        { "initial_layer_print_height", "0.2" },
        { "enable_support", "1" },
        { "support_type", "normal(auto)" },
        { "support_on_build_plate_only", "1" },
        { "support_filament", "0" },
        { "support_interface_filament", "0" },
        { "support_filament_matching", "1" },
        { "wipe_tower_x", "15" },
        { "wipe_tower_y", "15" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
    });
    // A stem under a wide cap: the cap's underside needs support.
    TriangleMesh mesh = make_cube(10, 10, 6);
    mesh.translate(10., 10., 0.);
    TriangleMesh cap = make_cube(30, 30, 2);
    cap.translate(0., 0., 6.);
    mesh.merge(cap);
    Print        print;
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "mixed_row_capped_stem";
    ModelVolume *v      = object->add_volume(std::move(mesh));
    v->config.set("extruder", 4); // the mixed row after 3 physical filaments
    object->add_instance()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    print.apply(model, config);
    print.apply(model, config);
    print.set_status_silent();
    REQUIRE(print.mixed_filament_manager().mixed_filament_from_id(4, 3) != nullptr);
    REQUIRE(print.mixed_filament_manager().mixed_filament_from_id(4, 3)->has_gradient_stops() == stops);
    const std::string gcode = Test::gcode(print);
    REQUIRE(!gcode.empty());
    REQUIRE(print.has_wipe_tower() == !tower.empty());

    const PrintObject &po        = *print.objects().front();
    size_t             visited   = 0;
    size_t             supported = 0;
    for (const SupportLayer *layer : po.support_layers()) {
        INFO("support layer at " << layer->print_z);
        visited += layer->chameleon_interface_visited ? 1 : 0;
        if (!layer->interface_by_extruder.empty() || !layer->support_fills.entities.empty())
            ++supported;
        for (const auto &[extruder, bucket] : layer->interface_by_extruder)
            CHECK(extruder < 3);
        CHECK(layer->chameleon_residual_extruder < 3);
    }
    REQUIRE(supported > 0);
    REQUIRE(visited > 0); // the matching pass ran

    // No tool past the physical filaments, in the G-code or on the tower.
    std::istringstream lines(gcode);
    for (std::string line; std::getline(lines, line);)
        if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
            INFO(line);
            CHECK(std::stoi(line.substr(1)) < 3);
        }
    if (!tower.empty())
        for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes)
            for (const WipeTower::ToolChangeResult &tc : layer)
                CHECK(tc.new_tool < 3);
}

// A ramp that never reaches 40 % for its minor component (0.9 -> 0.7 at 0.2 mm, 0.08 mm floor) is still planned: the
// layer holds both floors (0.16 mm), so the minor component's carried share prints a floor-height pass now and then.
TEST_CASE("Mixed Z gradient: a ramp outside the split zone is planned with carried passes", "[MixedSublayer][Slice][ZGradient]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    Print          print;
    Model          model;
    MixgradOptions opt;
    opt.sublayer = true;
    opt.start    = 0.9f;
    opt.end      = 0.7f;
    slice_gradient_cubes(print, model, true, opt);
    const PrintObject &object = *print.objects().front();
    REQUIRE(!object.local_z_intervals().empty());
    const std::vector<MixgradPlanLayer> plan = mixgrad_plan_layers(object);
    size_t two_pass = 0;
    double a = 0., h = 0.;
    for (size_t i = 1; i < plan.size(); ++i) {
        INFO("layer " << i);
        for (double ph : plan[i].h)
            CHECK((ph == 0. || ph >= 0.08 - 1e-6));
        if (plan[i].passes >= 2)
            ++two_pass;
        a += plan[i].h[0];
        h += plan[i].h[0] + plan[i].h[1];
    }
    CHECK(two_pass > 10);
    REQUIRE(h > 0.);
    CHECK_THAT(a / h, WithinAbs(0.8, 0.03));
}

// ---- Rafts ------------------------------------------------------------------------------------------------

TEST_CASE("Mixed filament: a raft prints with a loaded filament", "[MixedSublayer][Slice][Raft]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    const int  raft_layers = GENERATE(2, 3, 5);
    const bool plain_part  = GENERATE(false, true);
    CAPTURE(raft_layers, plain_part);

    DynamicPrintConfig config = mixed_sublayer_config(false, false);
    config.set_deserialize_strict({ { "raft_layers", std::to_string(raft_layers) }, { "enable_support", "0" } });
    Print print;
    Model model;
    auto  add_cube = [&model](double size, double x, int filament) {
        ModelObject *object = model.add_object();
        object->name        = "cube";
        object->add_volume(TriangleMesh(its_make_cube(size, size, 3.)))->config.set("extruder", filament);
        object->add_instance()->set_offset(Vec3d(x, 0., 0.));
        object->ensure_on_bed();
    };
    // The mixed row is filament 3. A plain part beside it is the smaller one, so the mixed one leads the first layer's order.
    add_cube(20., 0., 3);
    if (plain_part)
        add_cube(8., 60., 1);
    print.apply(model, config);
    print.set_status_silent();
    print.process();

    const PrintObject &object = *print.objects().front();
    REQUIRE(object.slicing_parameters().raft_layers() == size_t(raft_layers));
    const double first_object_z = object.layers().front()->print_z;
    auto         check          = [first_object_z](const ToolOrdering &ordering) {
        std::set<unsigned int> raft;
        size_t                 object_layers = 0;
        for (const LayerTools &lt : ordering) {
            INFO("layer at " << lt.print_z);
            for (unsigned int extruder : lt.extruders)
                CHECK(extruder < 2);
            if (lt.print_z < first_object_z - EPSILON)
                raft.insert(lt.extruders.begin(), lt.extruders.end());
            else
                ++object_layers;
        }
        CHECK(object_layers > 10);
        // One filament for the whole raft, the one the mixed part starts with (A).
        CHECK(raft == std::set<unsigned int>{ 0 });
    };
    SECTION("all objects at once") { check(ToolOrdering(print, (unsigned int) -1, false)); }
    SECTION("one object")          { check(ToolOrdering(object, (unsigned int) -1, false)); }
}

TEST_CASE("Mixed sublayer: the passes over a raft stay inside their layer", "[MixedSublayer][Slice][Raft]")
{
    const MixsubAutoGenerateOff auto_generate_off;
    const bool ratio       = GENERATE(true, false);
    const int  raft_layers = GENERATE(0, 2);
    CAPTURE(ratio, raft_layers);

    DynamicPrintConfig config = mixed_sublayer_config(ratio, ! ratio);
    config.set_deserialize_strict({ { "raft_layers", std::to_string(raft_layers) }, { "enable_support", "0" }, { "z_hop", "0,0" } });
    Print print;
    Model model;
    slice_painted_cube(print, model, config, false);
    const std::string gcode = Test::gcode(print);
    const PrintObject &object = *print.objects().front();
    REQUIRE(object.slicing_parameters().raft_layers() == size_t(raft_layers));

    double             z = 0., layer_z = 0., last_layer_z = 0.;
    size_t             split_layers = 0, outside = 0;
    std::set<int>      zs_of_layer;
    std::ostringstream first_outside;
    std::istringstream in(gcode);
    std::string        line;
    while (std::getline(in, line)) {
        if (line.rfind(";Z:", 0) == 0) {
            split_layers += zs_of_layer.size() > 1;
            zs_of_layer.clear();
            last_layer_z = layer_z;
            layer_z      = std::atof(line.c_str() + 3);
            continue;
        }
        if (line.rfind("G1 ", 0) != 0)
            continue;
        if (const size_t pos = line.find(" Z"); pos != std::string::npos)
            z = std::atof(line.c_str() + pos + 2);
        const size_t epos = line.find(" E");
        if (layer_z == 0. || epos == std::string::npos || std::atof(line.c_str() + epos + 2) <= 0. ||
            (line.find(" X") == std::string::npos && line.find(" Y") == std::string::npos))
            continue;
        zs_of_layer.insert(int(std::lround(z * 1000.)));
        if (z > layer_z + 0.002 || z < last_layer_z + 0.002)
            if (outside++ < 5)
                first_outside << z << " in the layer up to " << layer_z << "; ";
    }
    INFO("extrusions outside their layer: " << first_outside.str());
    CHECK(outside == 0);
    CHECK(split_layers > 4);
}
