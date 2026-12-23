// Adaptive and support cubic infill of objects with more than one region. The octree both patterns are drawn from used
// to be built once per object, at the average line spacing of the regions and the line count of the first one.
// Its mesh also stood on the bed when the object is printed on a raft.
// See also "Adaptive infill fills each body like the body sliced alone" in test_fill.cpp.

#include <catch2/catch.hpp>

#include <algorithm>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "libslic3r/AABBTreeLines.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Fill/FillAdaptive.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;

namespace {

using Options = std::vector<std::pair<std::string, std::string>>;

// What the sparse infill of a box is made of.
struct Sparse
{
    double         object{ 0. };   // mm of path away from the modifier, x < -2
    double         modifier{ 0. }; // mm of path well inside it, x > 2
    std::set<long> spacings;       // distinct octree line spacings of the regions, in um
    std::vector<Polylines> layers; // the paths of each object layer
};

// A 40 x 40 x 12 mm box, two of them with two_bodies, with a modifier over the half at x > 0 of each.
Sparse slice_box(const Options &options, const Options &modifier_options, bool two_bodies = false)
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
    for (double y : two_bodies ? std::vector<double>{ -30., 30. } : std::vector<double>{ 0. })
        object->add_volume(TriangleMesh(its_make_cube(40., 40., 12.)), ModelVolumeType::MODEL_PART, false)->set_offset(Vec3d(-20., y - 20., 0.));
    if (! modifier_options.empty()) {
        ModelVolume *modifier = object->add_volume(TriangleMesh(its_make_cube(40., 140., 30.)), ModelVolumeType::PARAMETER_MODIFIER, false);
        modifier->set_offset(Vec3d(0., -70., -5.));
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

    Sparse             out;
    const PrintObject &print_object = *print.objects().front();
    for (double spacing : FillAdaptive::adaptive_fill_line_spacing(print_object))
        if (spacing > 0.)
            out.spacings.insert(std::lround(1000. * spacing));
    for (const Layer *layer : print_object.layers()) {
        out.layers.emplace_back();
        for (const LayerRegion *region : layer->regions())
            for (const ExtrusionEntity *entity : region->fills.flatten().entities)
                if (entity->role() == erInternalInfill) {
                    Polylines polylines;
                    entity->collect_polylines(polylines);
                    append(out.layers.back(), polylines);
                    for (const Polyline &pl : polylines) {
                        // In steps, as one infill line may cross the border. Object coordinates have the object's middle at the origin.
                        const Points steps = pl.equally_spaced_points(scale_(0.2));
                        for (const Point &pt : steps)
                            if (const double x = unscale<double>(pt.x()); x < -2.)
                                out.object += 0.2;
                            else if (x > 2.)
                                out.modifier += 0.2;
                    }
                }
    }
    return out;
}

// Share of the paths of a layer that the same layer of the other object does not repeat.
double unmatched(const Polylines &a, const Polylines &b)
{
    size_t sampled = 0, missed = 0;
    for (const auto &[paths, other] : { std::make_pair(&a, &b), std::make_pair(&b, &a) }) {
        const AABBTreeLines::LinesDistancer<Line> distancer(to_lines(*other));
        for (const Polyline &pl : *paths)
            for (const Point &pt : pl.equally_spaced_points(scale_(0.2))) {
                ++ sampled;
                missed += other->empty() || distancer.distance_from_lines<false>(pt) > scale_(0.05);
            }
    }
    return sampled == 0 ? 0. : double(missed) / double(sampled);
}

Options with(const std::string &pattern, const std::string &density)
{
    return { { "sparse_infill_pattern", pattern }, { "sparse_infill_density", density } };
}

} // namespace

TEST_CASE("Adaptive and support cubic infill of a modifier print at the density of the modifier", "[Fill][OctreeRegions][Regression]")
{
    const std::string pattern    = GENERATE(std::string("adaptivecubic"), std::string("supportcubic"));
    const bool        two_bodies = GENERATE(false, true);
    CAPTURE(pattern, two_bodies);

    const Sparse sparse = slice_box(with(pattern, "10%"), {}, two_bodies);
    const Sparse dense  = slice_box(with(pattern, "40%"), {}, two_bodies);
    const Sparse mixed  = slice_box(with(pattern, "10%"), with(pattern, "40%"), two_bodies);
    REQUIRE(sparse.object > 500.);
    REQUIRE(dense.modifier > 1.4 * sparse.modifier);
    // The part of each region away from the border prints as in an object of that density. The border adds a few links.
    CHECK(mixed.object == Approx(sparse.object).epsilon(0.08));
    CHECK(mixed.modifier == Approx(dense.modifier).epsilon(0.05));
    CHECK(sparse.spacings.size() == 1);
    CHECK(mixed.spacings.size() == 2);
}

TEST_CASE("Adaptive cubic infill of a modifier keeps to the lines and the pattern of its own region", "[Fill][OctreeRegions][Regression]")
{
    // Three lines next to each other are three times as far apart, for the same amount of filament.
    Options tripled = with("adaptivecubic", "15%");
    tripled.push_back({ "fill_multiline", "3" });
    const Sparse all_tripled = slice_box(tripled, {});
    const Sparse half        = slice_box(with("adaptivecubic", "15%"), { { "fill_multiline", "3" } });
    CHECK(half.modifier == Approx(all_tripled.modifier).epsilon(0.08));

    // The first region has no octree pattern at all, or the other one.
    const Sparse dense     = slice_box(with("adaptivecubic", "40%"), {});
    const Sparse in_grid   = slice_box(with("grid", "15%"), with("adaptivecubic", "40%"));
    const Sparse in_support = slice_box(with("supportcubic", "10%"), with("adaptivecubic", "40%"));
    CHECK(in_grid.modifier == Approx(dense.modifier).epsilon(0.05));
    CHECK(in_grid.spacings.size() == 1);
    CHECK(in_support.modifier == Approx(dense.modifier).epsilon(0.05));
}

TEST_CASE("Regions that share an adaptive cubic density share its line spacing", "[Fill][OctreeRegions]")
{
    const Sparse plain = slice_box(with("adaptivecubic", "15%"), {});
    const Sparse walls = slice_box(with("adaptivecubic", "15%"), { { "wall_loops", "4" } });
    CHECK(plain.spacings.size() == 1);
    CHECK(walls.spacings == plain.spacings);
}

TEST_CASE("Adaptive and support cubic infill on a raft is the infill of the object without the raft", "[Fill][OctreeRegions][Raft][Regression]")
{
    const std::string pattern    = GENERATE(std::string("adaptivecubic"), std::string("supportcubic"));
    const bool        two_bodies = GENERATE(false, true);
    const bool        modifier   = GENERATE(false, true);
    CAPTURE(pattern, two_bodies, modifier);
    // The raft layers count when the solid infill alternates its direction, which moves the edges of the bridges.
    Options options = with(pattern, "15%");
    options.push_back({ "solid_infill_rotate_template", "45" });
    options.push_back({ "independent_support_layer_height", "1" }); // or the gap is rounded to whole layers
    const Options other   = modifier ? with(pattern, "40%") : Options{};
    const Sparse  without = slice_box(options, other, two_bodies);
    REQUIRE(without.object > 500.);

    for (const auto &[raft_layers, raft_gap] : { std::make_pair("1", "0"), std::make_pair("3", "0.1"), std::make_pair("8", "0.25") }) {
        CAPTURE(raft_layers, raft_gap);
        Options raft = options;
        raft.push_back({ "raft_layers", raft_layers });
        raft.push_back({ "raft_contact_distance", raft_gap });
        const Sparse with_raft = slice_box(raft, other, two_bodies);
        REQUIRE(with_raft.layers.size() == without.layers.size());
        double worst = 0., total = 0.;
        size_t worst_layer = 0;
        for (size_t i = 0; i < without.layers.size(); ++ i) {
            const double share = unmatched(with_raft.layers[i], without.layers[i]);
            total += share;
            if (share > worst) {
                worst       = share;
                worst_layer = i;
            }
        }
        CAPTURE(worst_layer);
        // The lines are the same, but rounding may link them along the wall at their other ends, most of all at half the
        // height of the box. With the mesh standing on the bed most of each layer differed.
        CHECK(worst < 0.2);
        CHECK(total / double(without.layers.size()) < 0.01);
    }
}
