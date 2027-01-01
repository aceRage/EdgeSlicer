// Port of OrcaSlicer #18621 (tests/fff_print/test_bridge.cpp): with Extra perimeters on overhangs,
// a bridge between thin walls is left to the bridge infill, while ledges and corner shelves keep
// their extra perimeters.
#include <catch2/catch.hpp>

#include <cmath>
#include <string>
#include <tuple>

#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/libslic3r.h"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

template<typename Fn>
void for_each_extrusion_path(const ExtrusionEntityCollection &entities, Fn &&fn)
{
    for (const ExtrusionEntity *entity : entities.entities) {
        if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(entity))
            for_each_extrusion_path(*collection, fn);
        else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(entity))
            for (const ExtrusionPath &path : loop->paths)
                fn(path);
        else if (const auto *multi_path = dynamic_cast<const ExtrusionMultiPath *>(entity))
            for (const ExtrusionPath &path : multi_path->paths)
                fn(path);
        else if (const auto *path = dynamic_cast<const ExtrusionPath *>(entity))
            fn(*path);
    }
}

const LayerRegion *roof_region(const Print &print, size_t object_idx = 0)
{
    for (const Layer *layer : print.objects()[object_idx]->layers())
        if (std::abs(layer->print_z - 5.2) < EPSILON)
            return layer->regions().front();
    return nullptr;
}

} // namespace

TEST_CASE("Extra perimeters on overhangs leave what a bridge can span to the bridge", "[Bridge]")
{
    // The walls of the deck reach past most of these supports, or leave only a sliver of them below its infill.
    const auto [shape, thickness, wall_loops, bridged] = GENERATE(table<const char *, float, int, bool>({
        { "two walls",             0.8f, 3, true },
        { "two walls",             1.2f, 2, true },
        { "two walls",             1.2f, 3, true },
        { "two walls",             1.6f, 5, true },
        { "two walls",             10.f, 2, true },
        // A hole in the middle of the deck.
        { "two walls with a hole", 1.2f, 2, true },
        { "two walls with a hole", 10.f, 2, true },
        // A shelf in a corner, where most lines would end in the air, and a ledge.
        { "corner",                1.2f, 3, false },
        { "corner",                10.f, 2, false },
        { "small corner",          1.2f, 3, false },
        { "small corner",          10.f, 3, false },
        { "ledge",                 1.2f, 3, false },
        { "ledge",                 10.f, 2, false },
        { "short ledge",           10.f, 5, false },
        // A separate rib just past the free edge of a long ledge does not hold it.
        { "ledge beside a rib",    10.f, 2, false },
        { "ledge beside a rib",    10.f, 3, false },
        // Nor does a rib that joins it at one end only, across the slot between them. The infill comes close to the slot,
        // as this one prints with one wall on its bottom surfaces.
        { "ledge joined to a rib", 10.f, 2, false },
        { "ledge joined to a rib", 10.f, 3, false },
    }));
    const char *wall_generator = GENERATE("classic", "arachne");
    CAPTURE(shape, thickness, wall_loops, wall_generator);

    TriangleMesh mesh;
    auto add_box = [&mesh](float x, float y, float z, float size_x, float size_y, float size_z) {
        TriangleMesh box = make_cube(size_x, size_y, size_z);
        box.translate(x, y, z);
        mesh.merge(box);
    };
    const std::string name = shape;
    if (name == "two walls" || name == "two walls with a hole") {
        const float gap = 10.f, length = 2.f * thickness + gap;
        add_box(0.f, 0.f, 0.f, thickness, 20.f, 5.f);
        add_box(thickness + gap, 0.f, 0.f, thickness, 20.f, 5.f);
        if (name == "two walls")
            add_box(0.f, 0.f, 5.f, length, 20.f, 1.f);
        else {
            add_box(0.f, 0.f, 5.f, length, 8.f, 1.f);
            add_box(0.f, 12.f, 5.f, length, 8.f, 1.f);
            add_box(0.f, 8.f, 5.f, thickness + 3.f, 4.f, 1.f);
            add_box(thickness + 7.f, 8.f, 5.f, thickness + 3.f, 4.f, 1.f);
        }
    } else if (name == "corner" || name == "small corner") {
        const float side = thickness + (name == "corner" ? 15.f : 5.f);
        add_box(0.f, 0.f, 0.f, thickness, side, 5.f);
        add_box(0.f, 0.f, 0.f, side, thickness, 5.f);
        add_box(0.f, 0.f, 5.f, side, side, 1.f);
    } else if (name == "ledge beside a rib" || name == "ledge joined to a rib") {
        const bool joined = name == "ledge joined to a rib";
        add_box(0.f, 0.f, 0.f, thickness, 40.f, 5.f);
        add_box(0.f, 0.f, 5.f, thickness + 5.f, 40.f, 1.f);
        add_box(thickness + 5.3f, 0.f, 0.f, 2.f, 40.f, joined ? 6.f : 5.f);
        if (joined)
            add_box(thickness + 4.f, 0.f, 5.f, 2.f, 1.5f, 1.f);
    } else {
        add_box(0.f, 0.f, 0.f, thickness, 20.f, 5.f);
        add_box(0.f, 0.f, 5.f, thickness + (name == "ledge" ? 15.f : 3.f), 20.f, 1.f);
    }
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height",                  0.2 },
        { "initial_layer_print_height",    0.2 },
        { "wall_loops",                    wall_loops },
        { "wall_generator",                wall_generator },
        { "outer_wall_line_width",         0.42 },
        { "inner_wall_line_width",         0.45 },
        { "detect_overhang_wall",          true },
        { "extra_perimeters_on_overhangs", true },
        { "only_one_wall_bottom",          name == "ledge joined to a rib" },
        { "enable_support",                false },
    });
    Print print;
    init_and_process_print({ mesh }, print, config);
    const LayerRegion *deck = roof_region(print);
    REQUIRE(deck != nullptr);
    double bridge_lines = 0.;
    for_each_extrusion_path(deck->fills, [&bridge_lines](const ExtrusionPath &path) {
        if (path.role() == erBridgeInfill)
            bridge_lines += unscale<double>(path.length());
    });
    if (bridged)
        CHECK(bridge_lines > 100.);
    else
        CHECK(bridge_lines == 0.);
}
