// A thin modifier without top shell layers prints an open top. The part below the modifier used to print the shell for it
// (discover_vertical_shells() gathered the tops of all regions), so the infill was closed a layer or two further down.

#include <catch2/catch.hpp>

#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <string>

using namespace Slic3r;

namespace {

constexpr int TOP_LAYER = 29;

struct OpenTopBox
{
    Model model;
    Print print;

    // A box of 30 x 30 x 6 mm around the origin, layers 0 to 29. A modifier of 10 x 10 mm in the middle covers its two topmost layers.
    // With a step the box goes on beside the modifier: its top is not on the last layer, and the layers above it leave the modifier out.
    OpenTopBox(const std::string &shells, bool interface_shells, int modifier_top_layers, bool step)
    {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({{"layer_height", 0.2},
                                       {"initial_layer_print_height", 0.2},
                                       {"wall_loops", 2},
                                       {"top_shell_layers", 4},
                                       {"top_shell_thickness", 0.0},
                                       {"bottom_shell_layers", 3},
                                       {"bottom_shell_thickness", 0.0},
                                       {"sparse_infill_density", "15%"},
                                       {"ensure_vertical_shell_thickness", shells},
                                       {"interface_shells", interface_shells},
                                       {"skirt_loops", 0},
                                       {"brim_type", "no_brim"}});
        ModelObject *object = model.add_object();
        object->add_volume(TriangleMesh(its_make_cube(30., 30., 6.)), ModelVolumeType::MODEL_PART, false)->set_offset(Vec3d(-15., -15., 0.));
        if (step)
            object->add_volume(TriangleMesh(its_make_cube(30., 5., 3.)), ModelVolumeType::MODEL_PART, false)->set_offset(Vec3d(-15., 10., 6.));
        ModelVolume *modifier = object->add_volume(TriangleMesh(its_make_cube(10., 10., 1.)), ModelVolumeType::PARAMETER_MODIFIER, false);
        modifier->set_offset(Vec3d(-5., -5., 5.6));
        modifier->config.set("top_shell_layers", modifier_top_layers);
        object->add_instance();
        print.apply(model, config);
        print.set_status_silent();
        print.process();
        REQUIRE(print.objects().front()->layer_count() == TOP_LAYER + (step ? 16 : 1));
        REQUIRE(print.objects().front()->num_printing_regions() == 2);
    }

    // What the layer is filled with at a point: stCount for nothing.
    SurfaceType fill(int layer, double x, double y) const
    {
        const Point p = Point::new_scale(x, y);
        for (const LayerRegion *region : print.objects().front()->get_layer(layer)->regions())
            for (const Surface &surface : region->fill_surfaces.surfaces)
                if (surface.expolygon.contains(p))
                    return surface.surface_type;
        return stCount;
    }
    SurfaceType under_modifier(int layer) const { return fill(layer, 0.3, 0.2); }
    SurfaceType beside_modifier(int layer) const { return fill(layer, -10.3, 0.2); }
};

bool solid(SurfaceType type) { return type != stInternal && type != stCount; }

} // namespace

TEST_CASE("A thin modifier without top shell layers keeps its top open", "[Fill][OpenTopModifier][Regression]")
{
    const std::string shells           = GENERATE("none", "ensure_critical_only", "ensure_moderate", "ensure_all");
    const bool        interface_shells = GENERATE(false, true);
    const bool        step             = GENERATE(false, true);
    CAPTURE(shells, interface_shells, step);

    const OpenTopBox open(shells, interface_shells, 0, step);
    if (interface_shells) {
        // Both sides of the border have a shell of their own, as at any other border: the bottom shell of the modifier fills all of
        // its two layers, and the part below ends in a top.
        CHECK(open.under_modifier(TOP_LAYER) == stInternalSolid);
        CHECK(open.under_modifier(TOP_LAYER - 1) == stBottom);
        CHECK(open.under_modifier(TOP_LAYER - 2) == stTop);
        CHECK(solid(open.under_modifier(TOP_LAYER - 3)));
    } else
        for (int layer = TOP_LAYER; layer > TOP_LAYER - 8; --layer) {
            CAPTURE(layer);
            CHECK(open.under_modifier(layer) == stInternal);
        }
    // The rest of the top has its shell.
    CHECK(open.beside_modifier(TOP_LAYER) == stTop);
    for (int layer = TOP_LAYER - 1; layer > TOP_LAYER - 4; --layer) {
        CAPTURE(layer);
        CHECK(solid(open.beside_modifier(layer)));
    }
    CHECK(open.beside_modifier(TOP_LAYER - 5) == stInternal);
}

TEST_CASE("A thin modifier with top shell layers is closed below as before", "[Fill][OpenTopModifier]")
{
    const std::string shells           = GENERATE("none", "ensure_critical_only", "ensure_moderate", "ensure_all");
    const bool        interface_shells = GENERATE(false, true);
    const bool        step             = GENERATE(false, true);
    CAPTURE(shells, interface_shells, step);

    const OpenTopBox closed(shells, interface_shells, 1, step);
    CHECK(closed.under_modifier(TOP_LAYER) == stTop);
    // The shell of the part below, for the top of the modifier: only where the shells of all parts are planned as one.
    const bool together = shells == "ensure_all" && !interface_shells;
    CHECK(solid(closed.under_modifier(TOP_LAYER - 2)) == (together || interface_shells));
    CHECK(solid(closed.under_modifier(TOP_LAYER - 3)) == (together || interface_shells));
}
