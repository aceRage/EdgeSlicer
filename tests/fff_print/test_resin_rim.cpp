#include <catch2/catch.hpp>

#include "libslic3r/Exception.hpp"
#include "libslic3r/Layer.hpp"
#include "test_data.hpp"

using namespace Slic3r;

namespace {

DynamicPrintConfig rim_config(const char* generator)
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"wall_generator", generator},
                                   {"wall_loops", 2},
                                   {"top_shell_layers", 4},
                                   {"top_shell_thickness", 0.0},
                                   {"top_surface_density", "100%"},
                                   {"sparse_infill_density", "15%"},
                                   {"resin_rim_layers", 3}});
    return config;
}

bool has_fill(const Layer& layer, ExtrusionRole role)
{
    const auto fills = layer.get_region(0)->fills.flatten();
    for (const ExtrusionEntity* entity : fills.entities)
        if (entity->role() == role)
            return true;
    return false;
}

void check_rim(const Layer& layer, size_t count)
{
    const LayerRegion& region = *layer.get_region(0);
    CHECK_FALSE(region.slices.has(stTop));
    CHECK(region.fill_expolygons.empty());
    CHECK(region.fill_surfaces.empty());
    CHECK(region.thin_fills.empty());
    CHECK(region.fills.empty());
    const auto walls = region.perimeters.flatten();
    REQUIRE(walls.entities.size() == count);
    for (const ExtrusionEntity* wall : walls.entities) {
        CHECK(is_perimeter(wall->role()));
        CHECK(wall->is_loop());
        CHECK(wall->first_point() == wall->last_point());
    }
}

} // namespace

TEST_CASE("A resin rim moves the complete top shell below walls-only layers", "[ResinRim]")
{
    const char* generator      = GENERATE("classic", "arachne");
    const char* shells         = GENERATE("ensure_all", "none");
    const int   override_loops = GENERATE(0, 3);
    CAPTURE(generator, shells, override_loops);
    auto config = rim_config(generator);
    config.set_deserialize_strict({{"resin_rim_wall_loops", override_loops},
                                   {"ensure_vertical_shell_thickness", shells},
                                   {"only_one_wall_top", true},
                                   {"alternate_extra_wall", true},
                                   {"gap_infill_speed", "30"},
                                   {"ironing_type", "solid"}});
    Print print;
    Model model;
    Test::init_print({make_cube(30, 30, 6)}, print, model, config);
    print.process();

    // Zero-based: 0..29, roof on 26 at Z=5.4, first solid (possibly an internal bridge) on 23.
    const PrintObject& object = *print.objects().front();
    REQUIRE(object.layer_count() == 30);
    for (int i = 27; i <= 29; ++i)
        check_rim(*object.get_layer(i), override_loops == 0 ? 2 : 3);
    const Layer& floor = *object.get_layer(26);
    CHECK(floor.get_region(0)->fill_surfaces.has(stTop));
    CHECK(has_fill(floor, erTopSolidInfill));
    CHECK(has_fill(floor, erIroning));
    CHECK(floor.get_region(0)->perimeters.items_count() == 2);
    for (int i = 23; i <= 26; ++i) {
        CAPTURE(i);
        const Layer& layer = *object.get_layer(i);
        CHECK_FALSE(layer.get_region(0)->fills.empty());
        CHECK_FALSE(has_fill(layer, erInternalInfill));
    }
    CHECK(has_fill(*object.get_layer(22), erInternalInfill));
}

TEST_CASE("Resin rim respects minimum shell thickness and re-slices without stale walls or ironing", "[ResinRim]")
{
    auto config = rim_config(GENERATE("classic", "arachne"));
    config.set_deserialize_strict({{"top_shell_layers", 2}, {"top_shell_thickness", 1.0}, {"ironing_type", "topmost"}});
    Print print;
    Model model;
    Test::init_print({make_cube(30, 30, 6)}, print, model, config);
    print.process();
    const auto layer = [&print](int i) -> const Layer& { return *print.objects().front()->get_layer(i); };
    CHECK(has_fill(layer(26), erIroning));
    CHECK_FALSE(has_fill(layer(22), erInternalInfill));
    CHECK(has_fill(layer(21), erInternalInfill));
    check_rim(layer(29), 2);

    config.set_deserialize_strict({{"resin_rim_wall_loops", 1}});
    print.apply(model, config);
    CHECK_FALSE(print.is_step_done(posPerimeters));
    print.process();
    check_rim(layer(29), 1);

    config.set_deserialize_strict({{"resin_rim_layers", 0}});
    print.apply(model, config);
    CHECK_FALSE(print.is_step_done(posPerimeters));
    print.process();
    CHECK(has_fill(layer(29), erTopSolidInfill));
    CHECK(has_fill(layer(29), erIroning));
    CHECK_FALSE(has_fill(layer(26), erIroning));
}

TEST_CASE("Unsafe or unprintable resin rims stop slicing instead of exposing infill", "[ResinRim]")
{
    auto         config = rim_config(GENERATE("classic", "arachne"));
    TriangleMesh plaque = make_cube(30, 30, 6);
    SECTION("No shell") { config.set_deserialize_strict({{"top_shell_layers", 0}}); }
    SECTION("Incomplete skin") { config.set_deserialize_strict({{"top_surface_density", "50%"}}); }
    SECTION("No walls") { config.set_deserialize_strict({{"wall_loops", 0}}); }
    SECTION("No floor") { config.set_deserialize_strict({{"resin_rim_layers", 30}}); }
    SECTION("Insufficient shell depth") { config.set_deserialize_strict({{"resin_rim_layers", 28}}); }
    SECTION("No opening")
    {
        config.set_deserialize_strict({{"resin_rim_wall_loops", 6}});
        plaque = make_cube(4, 30, 6);
    }
    SECTION("Varying contour") { plaque = Test::mesh(Test::TestMesh::pyramid); }
    Print print;
    Model model;
    Test::init_print({plaque}, print, model, config);
    REQUIRE_THROWS_AS(print.process(), SlicingError);
}
