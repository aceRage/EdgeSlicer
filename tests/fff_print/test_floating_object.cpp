// Per-object Auto-Drop (tests/design_per_object_auto_drop.md, section 3): a floating object keeps its gap at
// slice time (D5). Its lowest layers are empty, so it prints on supports or not at all, and
// PrintObject::slice raises SlicingObjectFloating (D6) whatever the object's Auto-Drop flag.

#include <catch2/catch.hpp>

#include <string>

#include "libslic3r/Exception.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

struct ObjPrint
{
    Print print;
    Model model;
};

DynamicPrintConfig floating_config(bool supports)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "enable_support",             supports ? "1" : "0" },
        { "support_type",               "normal(auto)" },
        { "skirt_loops",                "1" },
        { "brim_type",                  "outer_only" },
        { "brim_width",                 "3" },
    });
    return config;
}

// A 20 x 20 x 10 mm cube named `name` whose lowest point is `lift` mm above the bed.
void add_cube(ObjPrint &p, const char *name, double lift, bool auto_drop = false)
{
    ModelObject *object = p.model.add_object();
    object->name        = name;
    object->add_volume(TriangleMesh(its_make_cube(20., 20., 10.)));
    object->add_instance()->set_offset(Vec3d(100., 100., lift));
    object->auto_drop = auto_drop;
    object->ensure_on_bed();
}

// False when process() stopped with SlicingErrors (the empty first layer, supports off).
bool process(ObjPrint &p, const DynamicPrintConfig &config, std::string *error = nullptr)
{
    for (ModelObject *object : p.model.objects)
        p.print.auto_assign_extruders(object);
    p.print.apply(p.model, config);
    p.print.set_status_silent();
    try {
        p.print.process();
    } catch (const SlicingErrors &e) {
        if (error != nullptr && !e.errors_.empty())
            *error = e.errors_.front().what();
        return false;
    }
    return true;
}

std::string floating_warning(const PrintObject &po)
{
    for (const PrintStateBase::Warning &w : po.step_state_with_warnings(posSlice).warnings)
        if (w.message_id == int(PrintStateBase::SlicingObjectFloating))
            return w.message;
    return {};
}

} // namespace

TEST_CASE("Floating object, supports off: empty lowest layers, the floating warning, and the empty-layer stop", "[FloatingObject]")
{
    ObjPrint p;
    add_cube(p, "lifted cube", 5.);
    std::string error;
    const bool  processed = process(p, floating_config(false), &error);
    REQUIRE(p.print.objects().size() == 1);
    const PrintObject &po = *p.print.objects().front();

    // D5: the gap is kept. The layers start at the bed and the first 25 (0.2 mm each) are empty.
    REQUIRE(po.layers().size() > 25);
    CHECK(po.layers().front()->lslices.empty());
    CHECK(po.layers()[24]->lslices.empty());
    CHECK_FALSE(po.layers()[25]->lslices.empty());
    REQUIRE(po.floating_gap().has_value());
    CHECK_THAT(*po.floating_gap(), WithinAbs(5., 0.21));

    // D6: one non-critical warning naming the object and the height.
    const std::string msg = floating_warning(po);
    INFO(msg);
    REQUIRE_FALSE(msg.empty());
    CHECK(msg.find("lifted cube") != std::string::npos);
    CHECK(msg.find("5.00 mm") != std::string::npos);
    CHECK(msg.find("Auto-Drop") != std::string::npos);

    // Section 6: with nothing on the first layer GCode::collect_layers_to_print stops the slice.
    INFO(error);
    CHECK_FALSE(processed);
    CHECK(error.find("empty initial layer") != std::string::npos);
}

TEST_CASE("Floating object, supports on: supports rise from the bed and the object prints at its gap", "[FloatingObject][slow]")
{
    ObjPrint p;
    add_cube(p, "lifted cube", 5.);
    REQUIRE(process(p, floating_config(true)));
    const PrintObject &po = *p.print.objects().front();

    // Supports start at the bed, under the object's first layer.
    REQUIRE_FALSE(po.support_layers().empty());
    CHECK(po.support_layers().front()->print_z < 0.21);
    bool support_extruded_below = false;
    for (const SupportLayer *layer : po.support_layers())
        if (layer->print_z < 5. && layer->has_extrusions())
            support_extruded_below = true;
    CHECK(support_extruded_below);

    // The object's first extruded layer sits on the gap.
    const Layer *first_printed = nullptr;
    for (const Layer *layer : po.layers())
        if (layer->has_extrusions()) {
            first_printed = layer;
            break;
        }
    REQUIRE(first_printed != nullptr);
    CHECK_THAT(first_printed->bottom_z(), WithinAbs(5., 0.21));

    // The warning does not depend on supports.
    CHECK_FALSE(floating_warning(po).empty());
    // A skirt is still made around the plate (section 6).
    CHECK_FALSE(p.print.skirt().empty());
}

TEST_CASE("Floating object warning: not for an object on the bed, nor for one with Auto-Drop on", "[FloatingObject]")
{
    SECTION("on the bed")
    {
        ObjPrint p;
        add_cube(p, "cube", 0.);
        CHECK(process(p, floating_config(false)));
        const PrintObject &po = *p.print.objects().front();
        CHECK_FALSE(po.floating_gap().has_value());
        CHECK(floating_warning(po).empty());
    }
    SECTION("Auto-Drop on: ensure_on_bed puts it on the bed, no warning")
    {
        ObjPrint p;
        add_cube(p, "cube", 5., true);
        CHECK(process(p, floating_config(false)));
        CHECK(floating_warning(*p.print.objects().front()).empty());
    }
}
