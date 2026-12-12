// Support overlap check (Support/SupportOverlapCheck.hpp, PR #1431): support extrusions inside the object's own
// slices raise one non-critical warning; normal tree and normal support slices raise none.

#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Support/SupportOverlapCheck.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

indexed_triangle_set overlap_box_its(double x0, double y0, double z0, double dx, double dy, double dz)
{
    indexed_triangle_set its = its_make_cube(dx, dy, dz);
    for (stl_vertex &v : its.vertices)
        v += Vec3f(float(x0), float(y0), float(z0));
    return its;
}

// A 6 x 6 mm pillar, 8 mm tall, with a 14 x 6 mm ledge on top reaching 8 mm out to one side: the ledge needs
// support down to the bed, beside the pillar.
indexed_triangle_set pillar_with_ledge_its()
{
    indexed_triangle_set its = overlap_box_its(0., 0., 0., 6., 6., 8.);
    its_merge(its, overlap_box_its(0., 0., 8., 14., 6., 2.));
    return its;
}

DynamicPrintConfig overlap_config(const char *support_type, const char *support_style)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "enable_support", 1 },
        { "support_type", support_type },
        { "support_style", support_style },
        { "support_threshold_angle", 30 },
        { "layer_height", 0.2 },
        { "initial_layer_print_height", 0.2 },
    });
    return config;
}

bool has_overlap_warning(const PrintObject &po)
{
    for (const PrintStateBase::Warning &w : po.step_state_with_warnings(posSupportMaterial).warnings)
        if (w.message_id == PrintStateBase::SlicingSupportOverlapsModel)
            return true;
    return false;
}

size_t overlap_support_paths(const PrintObject &po)
{
    size_t n = 0;
    for (const SupportLayer *l : po.support_layers())
        n += l->support_fills.flatten().entities.size();
    return n;
}

void overlap_slice(Print &print, Model &model, const DynamicPrintConfig &config)
{
    print.set_status_silent();
    init_print({ TriangleMesh(pillar_with_ledge_its()) }, print, model, config);
    print.process();
}

} // namespace

TEST_CASE("Support overlap check stays silent on normal support slices", "[TreeSupport][SupportOverlap]")
{
    for (const auto &[type, style] : { std::pair<const char *, const char *>{ "tree(auto)", "organic" },
                                       { "tree(auto)", "default" },
                                       { "normal(auto)", "default" } }) {
        SECTION(std::string(type) + " " + style) {
            Print print;
            Model model;
            overlap_slice(print, model, overlap_config(type, style));
            const PrintObject &po = *print.objects().front();
            REQUIRE(overlap_support_paths(po) > 0);
            const support_overlap::Report report = support_overlap::check(po);
            INFO("layers " << report.layers << " first z " << report.first_z << " max area " << report.max_area_mm2);
            CHECK(report.empty());
            CHECK(! has_overlap_warning(po));
        }
    }
}

TEST_CASE("Support overlap check reports support printed inside the part", "[TreeSupport][SupportOverlap]")
{
    Print print;
    Model model;
    overlap_slice(print, model, overlap_config("tree(auto)", "organic"));
    PrintObject &po = *print.objects().front();
    REQUIRE(support_overlap::check(po).empty());

    // The support layer at an object layer's height in the pillar, about 3 mm up.
    SupportLayer *target = nullptr;
    const Layer  *layer  = nullptr;
    for (SupportLayer *s : po.support_layers())
        if (target == nullptr && s->print_z > 3. && s->print_z < 7. && ! s->support_fills.entities.empty())
            for (const Layer *l : po.layers())
                if (std::abs(l->print_z - s->print_z) < EPSILON && ! l->lslices.empty()) {
                    target = s;
                    layer  = l;
                    break;
                }
    REQUIRE(target != nullptr);
    const BoundingBox bb = get_extents(layer->lslices);
    const Point       c  = bb.center();
    auto add_line = [&](const Point &a, const Point &b) {
        auto *coll = new ExtrusionEntityCollection();
        auto *path = new ExtrusionPath(erSupportMaterial, 0.05, 0.42f, 0.2f);
        path->polyline.points = { a, b };
        coll->entities.push_back(path);
        target->support_fills.entities.push_back(coll);
    };

    SECTION("a line through the pillar") {
        // 4 mm across the middle of the 6 mm pillar: 4 x 0.42 = 1.68 mm^2 inside.
        add_line(c - Point(scaled<coord_t>(2.), 0), c + Point(scaled<coord_t>(2.), 0));
        const support_overlap::Report report = support_overlap::check(po);
        CHECK(report.layers == 1);
        CHECK(report.first_z == Approx(target->print_z));
        CHECK(report.max_area_mm2 == Approx(4. * 0.42).epsilon(0.02));
        const std::string text = support_overlap::warning_text(report, po.model_object()->name);
        CHECK(text.find(po.model_object()->name) != std::string::npos);
        CHECK(text.find("1 layer") != std::string::npos);
    }
    SECTION("a line along the outline, just outside it, does not count") {
        const coord_t y = bb.min.y() - scaled<coord_t>(0.01);
        add_line(Point(bb.min.x(), y), Point(bb.max.x(), y));
        CHECK(support_overlap::check(po).empty());
    }
    SECTION("a tiny poke under the area limit does not count") {
        // 0.1 mm inside x 0.42 = 0.042 mm^2 < 0.05 mm^2.
        const coord_t y = (bb.min.y() + bb.max.y()) / 2;
        add_line(Point(bb.min.x() - scaled<coord_t>(1.), y), Point(bb.min.x() + scaled<coord_t>(0.1), y));
        CHECK(support_overlap::check(po).empty());
    }
}
