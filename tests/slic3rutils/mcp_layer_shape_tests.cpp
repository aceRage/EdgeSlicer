#include <catch2/catch.hpp>

// Edge (mcp gaps 23): what get_layer_shape says of a sliced object with a hole, against the sizes the object was made with.
// The rules on hand-made layers are in tests/automation/test_mcp_layer_shape.cpp.

#include "slic3r/GUI/Mcp/LayerShape.hpp"

#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <nlohmann/json.hpp>

#include <utility>

using namespace Slic3r;
using namespace Slic3r::GUI::Mcp;
using Catch::Matchers::WithinAbs;
using nlohmann::json;

namespace {

void check_box(const json& box, double x0, double y0, double x1, double y1)
{
    INFO(box.dump());
    REQUIRE(box.is_object());
    CHECK_THAT(box["min"][0].get<double>(), WithinAbs(x0, 0.005));
    CHECK_THAT(box["min"][1].get<double>(), WithinAbs(y0, 0.005));
    CHECK_THAT(box["max"][0].get<double>(), WithinAbs(x1, 0.005));
    CHECK_THAT(box["max"][1].get<double>(), WithinAbs(y1, 0.005));
}

} // namespace

TEST_CASE("get_layer_shape: a sliced object has the sizes it was made with", "[Mcp][McpLayerShape]")
{
    // 30 x 20 x 4 with a hole of 6 x 4 around (5, 3) from its middle; the second copy is turned by 90 degrees.
    Model        model;
    ModelObject* object = model.add_object();
    object->name        = "plate";
    TriangleMesh body   = make_cube(30, 20, 4);
    body.translate(-15.f, -10.f, 0.f);
    object->add_volume(std::move(body));
    TriangleMesh drill = make_cube(6, 4, 6);
    drill.translate(2.f, 1.f, -1.f);
    object->add_volume(std::move(drill), ModelVolumeType::NEGATIVE_VOLUME);
    object->add_instance()->set_offset(Vec3d(60, 70, 0));
    ModelInstance* turned = object->add_instance();
    turned->set_offset(Vec3d(120, 70, 0));
    turned->set_rotation(Vec3d(0, 0, PI / 2));

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"layer_height", 0.2}, {"initial_layer_print_height", 0.2}, {"elefant_foot_compensation", 0}, {"wall_loops", 2}});
    Print print;
    print.set_status_silent();
    print.apply(model, config);
    print.process();
    REQUIRE(print.objects().size() == 2);

    LayerShapeQuery query;
    query.surfaces = true;
    query.lines    = true;
    int turned_seen = 0;
    for (const PrintObject* sliced : print.objects()) {
        REQUIRE(sliced->instances().size() == 1);
        const bool   is_turned = sliced->instances().front().model_instance->get_rotation(Z) > 1.;
        const Point  shift     = sliced->instances().front().shift_without_plate_offset();
        const double cx = is_turned ? 120 : 60, cy = 70;
        turned_seen += is_turned ? 1 : 0;
        INFO("turned " << is_turned);
        REQUIRE(sliced->layer_count() == 20);

        query.at = {Vec2d(cx + (is_turned ? -3 : 5), cy + (is_turned ? 5 : 3)), Vec2d(cx, cy - 5)};
        const json last = layer_shape_json(layer_geometry(*sliced->get_layer(19), {}, shift), query);
        CHECK_THAT(last["outline"]["area"].get<double>(), WithinAbs(600. - 24., 0.05));
        CHECK(last["outline"]["island_count"] == 1);
        CHECK(last["outline"]["hole_count"] == 1);
        if (is_turned) {
            check_box(last["outline"]["box"], 110, 55, 130, 85);
            check_box(last["outline"]["islands"][0]["holes"][0]["box"], 115, 72, 119, 78);
        } else {
            check_box(last["outline"]["box"], 45, 60, 75, 80);
            check_box(last["outline"]["islands"][0]["holes"][0]["box"], 62, 71, 68, 75);
        }
        CHECK(last["lines"]["Outer wall"]["count"] == 2); // the outline and the hole
        CHECK(last["lines"].contains("Top surface"));
        CHECK(last["surfaces"].contains("top"));
        CHECK(last["at"][0]["place"] == "hole");
        CHECK(last["at"][1]["surface"] == "top");
        CHECK(last["at"][1]["object_above"] == false);
        CHECK(last["at"][1]["object_below"] == true);
        CHECK(last["at"][1]["nearest_line"]["covers"] == true);

        const json middle = layer_shape_json(layer_geometry(*sliced->get_layer(10), {}, shift), query);
        CHECK(middle["surfaces"].contains("sparse"));
        CHECK_FALSE(middle["surfaces"].contains("top"));
        CHECK(middle["at"][1]["object_above"] == true);
        CHECK(layer_shape_json(layer_geometry(*sliced->get_layer(0), {}, shift), query)["at"][1]["object_below"].is_null());
    }
    CHECK(turned_seen == 1);
}
