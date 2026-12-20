#include <catch2/catch.hpp>

#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;

namespace {
double sparse_length(const Layer& layer)
{
    double length = 0.;
    for (const LayerRegion* region : layer.regions()) {
        const auto paths = region->fills.flatten();
        for (const auto* path : paths.entities)
            if (path->role() == erInternalInfill)
                length += path->length();
    }
    return length;
}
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
}
