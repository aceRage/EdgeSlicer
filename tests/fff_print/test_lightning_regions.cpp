// Lightning infill of objects with more than one region, and of objects on a raft. Its trees are grown once per object,
// by a generator that took its settings from the first region whatever that region prints, and that knows no raft layers.

#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

using namespace Slic3r;

namespace {

using Options = std::vector<std::pair<std::string, std::string>>;

// Length in mm of the sparse infill of each object layer, for the two halves of the object.
struct SparseLengths
{
    std::vector<double> object;   // x < 0
    std::vector<double> modifier; // x > 0
};

double sum(const std::vector<double> &lengths)
{
    double out = 0.;
    for (double l : lengths)
        out += l;
    return out;
}

// A 30 x 30 x 10 mm box with a modifier over the half at x > 0, or the other half (none when modifier_options is empty).
SparseLengths slice_box(const Options &options, const Options &modifier_options, bool other_half = false)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "2" },
        { "top_shell_layers", "3" },
        { "bottom_shell_layers", "3" },
        { "top_shell_thickness", "0" },
        { "bottom_shell_thickness", "0" },
    });
    for (const auto &o : options)
        config.set_deserialize_strict(o.first, o.second);

    Print        print;
    Model        model;
    ModelObject *object = model.add_object();
    ModelVolume *box    = object->add_volume(TriangleMesh(its_make_cube(30., 30., 10.)));
    box->set_offset(Vec3d(-15., -15., 0.));
    if (! modifier_options.empty()) {
        ModelVolume *modifier = object->add_volume(TriangleMesh(its_make_cube(20., 40., 20.)), ModelVolumeType::PARAMETER_MODIFIER);
        modifier->set_offset(Vec3d(other_half ? -20. : 0., -20., -5.));
        ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Disable);
        for (const auto &o : modifier_options)
            modifier->config.set_deserialize(o.first, o.second, substitutions);
    }
    object->add_instance();
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.set_status_silent();
    print.process();

    SparseLengths out;
    for (const Layer *layer : print.objects().front()->layers()) {
        double lengths[2] = { 0., 0. };
        for (const LayerRegion *region : layer->regions())
            for (const ExtrusionEntity *entity : region->fills.flatten().entities)
                if (entity->role() == erInternalInfill) {
                    Polylines polylines;
                    entity->collect_polylines(polylines);
                    for (const Polyline &pl : polylines)
                        for (size_t i = 1; i < pl.points.size(); ++ i)
                            // Object coordinates have the object's middle at the origin.
                            lengths[pl.points[i - 1].x() + pl.points[i].x() > 0] += unscale<double>((pl.points[i] - pl.points[i - 1]).cast<double>().norm());
                }
        out.object.push_back(lengths[0]);
        out.modifier.push_back(lengths[1]);
    }
    return out;
}

Options lightning(const std::string &density)
{
    return { { "sparse_infill_pattern", "lightning" }, { "sparse_infill_density", density } };
}

} // namespace

TEST_CASE("Lightning infill of a modifier prints when the object has no infill", "[Lightning][LightningRegions][Regression]")
{
    // The object's density of 0 used to divide the trees' supporting radius: no layer of the modifier had any infill.
    const SparseLengths hollow = slice_box({ { "sparse_infill_density", "0%" } }, lightning("15%"));
    REQUIRE(hollow.modifier.size() == 50);
    CHECK(sum(hollow.object) == 0.);
    // The layer under the top shell holds it up.
    CHECK(hollow.modifier[46] > 20.);

    // The same as in an object that prints it, with a modifier that takes it out of the other half.
    const SparseLengths other = slice_box(lightning("15%"), { { "sparse_infill_density", "0%" } }, true);
    REQUIRE(sum(other.modifier) > 100.);
    CHECK(sum(hollow.modifier) == Approx(sum(other.modifier)).epsilon(0.02));
}

TEST_CASE("Lightning infill of a modifier prints at the modifier's density", "[Lightning][LightningRegions][Regression]")
{
    // The object's own infill: another pattern, or lightning at another density.
    const std::string object_pattern = GENERATE(std::string("grid"), std::string("lightning"));
    CAPTURE(object_pattern);
    const Options object_options = { { "sparse_infill_pattern", object_pattern }, { "sparse_infill_density", "15%" } };

    const SparseLengths low  = slice_box(object_options, lightning("10%"));
    const SparseLengths high = slice_box(object_options, lightning("40%"));
    REQUIRE(sum(low.modifier) > 50.);
    CHECK(sum(high.modifier) > 1.7 * sum(low.modifier));
    // The rest of the object keeps its own infill.
    REQUIRE(sum(low.object) > 100.);
    CHECK(sum(high.object) == Approx(sum(low.object)).epsilon(0.02));
}

TEST_CASE("Lightning angles of a modifier change the modifier only", "[Lightning][LightningRegions][Regression]")
{
    // Same density, width and speed: the two regions differ in nothing else that would keep their fills apart.
    auto modifier_at = [](const std::string &angle) {
        Options options = lightning("15%");
        for (const char *key : { "lightning_overhang_angle", "lightning_prune_angle", "lightning_straightening_angle" })
            options.push_back({ key, angle });
        return slice_box(lightning("15%"), options);
    };
    // Both differ from the object's 45 degrees, so both cut the object into the same two regions.
    const SparseLengths mild  = modifier_at("40");
    const SparseLengths steep = modifier_at("80");
    REQUIRE(sum(mild.modifier) > 100.);
    CHECK(std::abs(sum(steep.modifier) - sum(mild.modifier)) > 0.05 * sum(mild.modifier));
    CHECK(sum(steep.object) == Approx(sum(mild.object)).epsilon(0.02));
}

TEST_CASE("Lightning infill on a raft is the infill of the object without the raft", "[Lightning][LightningRegions][Regression]")
{
    // With fewer top layers than raft layers the trees were read past the last layer, which crashed.
    const std::string top_layers = GENERATE(std::string("5"), std::string("1"), std::string("0"));
    CAPTURE(top_layers);
    Options plain = lightning("15%");
    plain.push_back({ "top_shell_layers", top_layers });
    Options raft = plain;
    raft.push_back({ "raft_layers", "3" });

    const SparseLengths without = slice_box(plain, {});
    const SparseLengths with    = slice_box(raft, {});
    REQUIRE(with.object.size() == without.object.size());
    REQUIRE(sum(without.object) > 100.);
    for (size_t i = 0; i < without.object.size(); ++ i) {
        CAPTURE(i);
        CHECK(with.object[i] + with.modifier[i] == Approx(without.object[i] + without.modifier[i]).epsilon(0.02).margin(0.5));
    }
}
