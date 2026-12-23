#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;

namespace {
Polylines sparse_paths(const Layer& layer)
{
    Polylines lines;
    for (const LayerRegion* region : layer.regions()) {
        const auto paths = region->fills.flatten();
        for (const auto* path : paths.entities)
            if (path->role() == erInternalInfill)
                path->collect_polylines(lines);
    }
    return lines;
}

double sparse_length(const Layer& layer) { return total_length(sparse_paths(layer)); }
} // namespace

TEST_CASE("Reinforcement changes sparse extrusion below a thickness-limited top shell", "[UnderTopInfill][Print]")
{
    auto config = DynamicPrintConfig::full_print_config();
    REQUIRE(config.opt_int("under_top_infill_layers") == 0);
    REQUIRE(config.opt_enum<UnderTopInfillScope>("under_top_infill_scope") == UnderTopInfillScope::AllExposed);
    config.set_deserialize_strict({{"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"sparse_infill_density", "10%"},
                                   {"sparse_infill_pattern", "rectilinear"},
                                   {"top_shell_layers", 2},
                                   {"top_shell_thickness", 0.8},
                                   {"under_top_infill_layers", 3},
                                   {"under_top_infill_density", "40%"}});
    Model model;
    auto* plate = model.add_object();
    plate->add_volume(make_cube(40., 40., 4.));
    plate->add_instance();
    plate->ensure_on_bed();
    Print print;
    print.set_status_silent();
    const auto slice = [&]() {
        print.apply(model, config);
        print.process();
        REQUIRE(print.objects().size() == 1);
        REQUIRE(print.objects().front()->layer_count() == 20);
        return print.objects().front();
    };

    // The 0.8 mm minimum makes four solid layers (17–20), not two.
    const PrintObject* object = slice();
    const double       base   = sparse_length(*object->get_layer(12));
    REQUIRE(base > 0.);
    for (int n = 1; n <= 20; ++n) {
        CAPTURE(n);
        const Layer& layer = *object->get_layer(n - 1);
        const bool   dense = n >= 14 && n <= 16;
        CHECK(layer.under_top_infill_mask.empty() == !dense);
        if (dense)
            CHECK(sparse_length(layer) > 2.5 * base);
    }

    SECTION("A band prints at every layer even with combination enabled")
    {
        config.set_deserialize_strict({{"infill_combination", true}});
        object = slice();
        for (int n = 14; n <= 16; ++n)
            CHECK(sparse_length(*object->get_layer(n - 1)) > 2.5 * base);
    }
    SECTION("Disabling clears cached projections on re-slice")
    {
        config.set_deserialize_strict({{"under_top_infill_layers", 0}});
        object = slice();
        CHECK(object->get_layer(15)->under_top_infill_mask.empty());
        CHECK(sparse_length(*object->get_layer(15)) < 1.5 * base);
    }
    SECTION("A smaller target does not reduce existing infill")
    {
        config.set_deserialize_strict({{"under_top_infill_density", "5%"}});
        object = slice();
        CHECK(object->get_layer(15)->under_top_infill_mask.empty());
        CHECK(sparse_length(*object->get_layer(15)) > 0.8 * base);
    }
    SECTION("A denser modifier counts toward the depth without terminating the band")
    {
        plate->layer_config_ranges[{3.0, 3.2}].set_key_value("sparse_infill_density", new ConfigOptionPercent(60));
        object = slice();
        CHECK(object->get_layer(15)->under_top_infill_mask.empty());
        CHECK_FALSE(object->get_layer(14)->under_top_infill_mask.empty());
        CHECK_FALSE(object->get_layer(13)->under_top_infill_mask.empty());
        CHECK(object->get_layer(12)->under_top_infill_mask.empty());
    }
}

TEST_CASE("Reinforcement follows a local terrace and respects object overrides", "[UnderTopInfill][Print]")
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"sparse_infill_density", "10%"},
                                   {"sparse_infill_pattern", "rectilinear"},
                                   {"top_shell_layers", 4},
                                   {"under_top_infill_layers", 3},
                                   {"under_top_infill_density", "40%"}});
    Model model;
    for (int i = 0; i < 2; ++i) {
        auto* plate = model.add_object();
        plate->add_volume(make_cube(60., 30., 4.));
        plate->add_volume(make_cube(30., 30., 2.))->translate(0., 0., 4.);
        plate->add_instance()->set_offset(Vec3d(40. + i * 75., 40., 0.));
        plate->ensure_on_bed();
        if (i == 1)
            plate->config.set_key_value("under_top_infill_scope",
                                        new ConfigOptionEnum<UnderTopInfillScope>(UnderTopInfillScope::TopmostOnly));
    }
    Print print;
    print.set_status_silent();
    print.apply(model, config);
    print.process();
    REQUIRE(print.objects().size() == 2);

    int reinforced = 0;
    for (const PrintObject* object : print.objects()) {
        REQUIRE(object->layer_count() == 30);
        CHECK_FALSE(object->get_layer(25)->under_top_infill_mask.empty());
        // Only the right half is below the lower top. Measure inside equal windows, clear of anchors.
        const Layer& layer = *object->get_layer(14);
        const auto   lines = sparse_paths(layer);
        BoundingBox  left = get_extents(layer.lslices), right = left;
        left.max.x() = right.min.x() = left.center().x();
        left.offset(-scale_(4.));
        right.offset(-scale_(4.));
        const double low  = total_length(intersection_pl(lines, left.polygon()));
        const double high = total_length(intersection_pl(lines, right.polygon()));
        REQUIRE(low > 0.);
        if (object->config().under_top_infill_scope.value == UnderTopInfillScope::AllExposed) {
            ++reinforced;
            CHECK(high > 2.5 * low);
        } else {
            CHECK(layer.under_top_infill_mask.empty());
            CHECK(high < 1.5 * low);
        }
    }
    CHECK(reinforced == 1);

    // The left half should still combine through layers 14–15 while the right prints on both.
    config.set_deserialize_strict({{"infill_combination", true}, {"infill_combination_max_layer_height", "100%"}});
    print.apply(model, config);
    print.process();
    for (const PrintObject* object : print.objects()) {
        if (object->config().under_top_infill_scope.value != UnderTopInfillScope::AllExposed)
            continue;
        const Layer& layer    = *object->get_layer(14);
        bool         combined = false;
        for (const LayerRegion* region : layer.regions())
            for (const Surface& surface : region->fill_surfaces.surfaces)
                if (surface.surface_type == stInternal && surface.thickness_layers > 1) {
                    combined = true;
                    CHECK(intersection_ex(surface.expolygon, layer.under_top_infill_mask).empty());
                }
        CHECK(combined);
        CHECK(sparse_length(*object->get_layer(13)) > 0.);
    }
}

// Owner 2026-12-21: small flat tops stay reinforced by default (debossed text whose letter floors are
// filled with resin later). A 40 x 40 x 4 mm plate with a 1.5 mm wide, 1 mm deep recessed stroke.
TEST_CASE("A narrow recessed top is reinforced unless a minimum width skips it", "[UnderTopInfill][Print]")
{
    const double min_width = GENERATE(0., 2.);
    CAPTURE(min_width);
    auto config = DynamicPrintConfig::full_print_config();
    REQUIRE(config.opt_float("under_top_infill_min_width") == 0.);
    config.set_deserialize_strict({{"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"sparse_infill_density", "10%"},
                                   {"sparse_infill_pattern", "rectilinear"},
                                   {"top_shell_layers", 4},
                                   {"top_shell_thickness", 0.},
                                   {"under_top_infill_layers", 3},
                                   {"under_top_infill_density", "40%"},
                                   {"under_top_infill_min_width", min_width}});
    Model model;
    auto* plate = model.add_object();
    plate->add_volume(make_cube(40., 40., 3.));
    plate->add_volume(make_cube(19.25, 40., 1.))->translate(0., 0., 3.);
    plate->add_volume(make_cube(19.25, 40., 1.))->translate(20.75, 0., 3.);
    plate->add_instance()->set_offset(Vec3d(40., 40., 0.));
    plate->ensure_on_bed();
    Print print;
    print.set_status_silent();
    print.apply(model, config);
    print.process();
    REQUIRE(print.objects().size() == 1);
    const PrintObject& object = *print.objects().front();
    REQUIRE(object.layer_count() == 20);

    // The wide tops (layer 19, shell 16-19) keep their band on 13-15 in both cases.
    for (int i = 13; i <= 15; ++i) {
        CAPTURE(i);
        CHECK_FALSE(object.get_layer(i)->under_top_infill_mask.empty());
    }
    // The stroke's floor is the top of layer 14, its shell 11-14, its band 8-10, under the stroke only.
    const BoundingBox stroke = get_extents(object.get_layer(14)->lslices);
    const coord_t     middle = stroke.center().x();
    for (int i = 8; i <= 10; ++i) {
        CAPTURE(i);
        const ExPolygons& mask = object.get_layer(i)->under_top_infill_mask;
        if (min_width == 0.) {
            REQUIRE_FALSE(mask.empty());
            const BoundingBox box = get_extents(mask);
            CHECK(box.min.x() > middle - scale_(2.));
            CHECK(box.max.x() < middle + scale_(2.));
            CHECK(box.size().y() > scale_(30.));
        } else
            CHECK(mask.empty());
    }
    CHECK(object.get_layer(7)->under_top_infill_mask.empty());
}
