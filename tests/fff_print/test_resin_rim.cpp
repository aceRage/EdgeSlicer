#include <catch2/catch.hpp>

#include "libslic3r/Exception.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "test_data.hpp"

using namespace Slic3r;

namespace {

DynamicPrintConfig rim_config(const char* generator)
{
    auto config = DynamicPrintConfig::full_print_config();
    REQUIRE(config.opt_int("resin_rim_layers") == 0);
    REQUIRE(config.opt_int("resin_rim_wall_loops") == 0);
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
        const auto* loop = dynamic_cast<const ExtrusionLoop*>(wall);
        REQUIRE(loop != nullptr);
        REQUIRE_FALSE(loop->paths.empty());
        for (size_t i = 0; i < loop->paths.size(); ++i)
            CHECK(loop->paths[i].last_point() == loop->paths[(i + 1) % loop->paths.size()].first_point());
    }
}

// Every rim error names its object (several objects can share a plate) and carries the object's id,
// which the slicing error notification turns into a link to it. Returns the message.
std::string expect_rim_error(Print& print)
{
    std::string message;
    try {
        print.process();
        FAIL("slicing succeeded");
    } catch (const SlicingError& e) {
        message = e.what();
        CAPTURE(message);
        CHECK(message.find("object.stl") != std::string::npos);
        REQUIRE(print.objects().size() == 1);
        CHECK(e.objectId() == print.objects().front()->id().id);
    }
    return message;
}

} // namespace

TEST_CASE("A rim as tall as the object and spiral vase stop slicing with their own messages", "[ResinRim]")
{
    auto config = rim_config("classic");
    Print print;
    Model model;
    SECTION("Rim as tall as the object")
    {
        config.set_deserialize_strict({{"resin_rim_layers", 30}});
        Test::init_print({make_cube(30, 30, 6)}, print, model, config);
        const std::string message = expect_rim_error(print);
        CHECK(message.find("as tall as the object") != std::string::npos);
        CHECK(message.find("spiral") == std::string::npos);
    }
    SECTION("Spiral vase")
    {
        config.set_deserialize_strict({{"spiral_mode", true}});
        Test::init_print({make_cube(30, 30, 6)}, print, model, config);
        const std::string message = expect_rim_error(print);
        CHECK(message.find("spiral vase") != std::string::npos);
        CHECK(message.find("as tall as the object") == std::string::npos);
    }
}

// Seven 0.2 mm layers, rim 3: the floor is layer 3 and the shell below it can reach the first layer.
TEST_CASE("A floor exactly one top shell thick is accepted down to the first layer", "[ResinRim]")
{
    const char* generator     = GENERATE("classic", "arachne");
    const int   bottom_shells = GENERATE(0, 3);
    // Four layers by count, or one layer raised to 0.8 mm by the minimum thickness: both end on layer 0.
    const bool by_thickness = GENERATE(false, true);
    CAPTURE(generator, bottom_shells, by_thickness);
    auto config = rim_config(generator);
    config.set_deserialize_strict({{"bottom_shell_layers", bottom_shells},
                                   {"bottom_shell_thickness", 0.0},
                                   {"top_shell_layers", by_thickness ? 1 : 4},
                                   {"top_shell_thickness", by_thickness ? 0.8 : 0.0}});
    Print print;
    Model model;
    Test::init_print({make_cube(30, 30, 1.4)}, print, model, config);
    REQUIRE_NOTHROW(print.process());
    const PrintObject& object = *print.objects().front();
    REQUIRE(object.layer_count() == 7);
    for (int i = 4; i <= 6; ++i)
        check_rim(*object.get_layer(i), 2);
    CHECK(has_fill(*object.get_layer(3), erTopSolidInfill));
    // The whole floor is solid down to the bed, whatever the bottom shell count: no sparse infill anywhere.
    for (int i = 0; i <= 3; ++i) {
        CAPTURE(i);
        CHECK_FALSE(object.get_layer(i)->get_region(0)->fills.empty());
        CHECK_FALSE(has_fill(*object.get_layer(i), erInternalInfill));
    }
}

TEST_CASE("A floor thinner than one top shell is still refused", "[ResinRim]")
{
    auto config = rim_config(GENERATE("classic", "arachne"));
    SECTION("One layer short by count") { config.set_deserialize_strict({{"top_shell_layers", 5}}); }
    SECTION("Short of the minimum thickness") { config.set_deserialize_strict({{"top_shell_layers", 1}, {"top_shell_thickness", 1.0}}); }
    Print print;
    Model model;
    Test::init_print({make_cube(30, 30, 1.4)}, print, model, config);
    CHECK(expect_rim_error(print).find("too little height for the top shell") != std::string::npos);
}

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

TEST_CASE("A resin rim applies to its object only", "[ResinRim]")
{
    auto config = rim_config(GENERATE("classic", "arachne"));
    config.set_deserialize_strict({{"resin_rim_layers", 0}});
    Print print;
    Model model;
    Test::init_print({make_cube(30, 30, 6), make_cube(20, 20, 6)}, print, model, config);
    model.objects[1]->config.set("resin_rim_layers", 3);
    model.objects[1]->config.set("resin_rim_wall_loops", 1);
    print.apply(model, config);
    print.process();
    REQUIRE(print.objects().size() == 2);
    for (const PrintObject* object : print.objects()) {
        if (object->model_object()->id() == model.objects[1]->id()) {
            check_rim(*object->get_layer(29), 1);
            CHECK(has_fill(*object->get_layer(26), erTopSolidInfill));
        } else {
            CHECK(has_fill(*object->get_layer(29), erTopSolidInfill));
            CHECK_FALSE(has_fill(*object->get_layer(26), erTopSolidInfill));
        }
    }
}

TEST_CASE("Export keeps resin rim loops closed despite a seam gap", "[ResinRim]")
{
    auto config = rim_config(GENERATE("classic", "arachne"));
    config.set_deserialize_strict(
        {{"seam_gap", "2"}, {"use_relative_e_distances", true}, {"machine_start_gcode", ""}, {"machine_end_gcode", ""}});
    Print print;
    Model model;
    Test::init_print({make_cube(30, 30, 6)}, print, model, config);
    GCodeReader reader;
    reader.apply_config(config);
    std::vector<std::pair<Vec2d, Vec2d>> runs;
    bool                                 printing = false;
    reader.parse_buffer(Test::gcode(print), [&](GCodeReader& parser, const GCodeReader::GCodeLine& line) {
        if (line.dist_XY(parser) < EPSILON)
            return;
        if (line.new_Z(parser) < 5.5 || !line.extruding(parser)) {
            printing = false;
            return;
        }
        if (!printing)
            runs.emplace_back(Vec2d(parser.x(), parser.y()), Vec2d::Zero());
        runs.back().second = Vec2d(line.new_X(parser), line.new_Y(parser));
        printing           = true;
    });
    REQUIRE(runs.size() == 6);
    for (const auto& run : runs)
        CHECK((run.second - run.first).norm() < 0.002);
}

TEST_CASE("Unsafe or unprintable resin rims stop slicing instead of exposing infill", "[ResinRim]")
{
    auto config = rim_config(GENERATE("classic", "arachne"));
    auto reject = [&](std::initializer_list<ConfigBase::SetDeserializeItem> settings, const TriangleMesh& mesh) {
        config.set_deserialize_strict(settings);
        Print print;
        Model model;
        Test::init_print({mesh}, print, model, config);
        expect_rim_error(print);
    };
    const auto plaque = make_cube(30, 30, 6);
    SECTION("No shell") { reject({{"top_shell_layers", 0}}, plaque); }
    SECTION("Incomplete skin") { reject({{"top_surface_density", "50%"}}, plaque); }
    SECTION("No walls") { reject({{"wall_loops", 0}}, plaque); }
    SECTION("No floor") { reject({{"resin_rim_layers", 30}}, plaque); }
    SECTION("Insufficient shell depth") { reject({{"resin_rim_layers", 28}}, plaque); }
    SECTION("No opening") { reject({{"resin_rim_wall_loops", 6}}, make_cube(4, 30, 6)); }
    SECTION("Varying contour") { reject({}, Test::mesh(Test::TestMesh::pyramid)); }
    SECTION("A one-layer floor overhangs a narrow base")
    {
        auto base = make_cube(15, 15, 5.2);
        base.translate(7.5, 7.5, 0.);
        auto cap = make_cube(30, 30, 0.8);
        cap.translate(0., 0., 5.2);
        base.merge(cap);
        reject({{"top_shell_layers", 1}, {"bottom_shell_layers", 0}}, base);
    }
}
