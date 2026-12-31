// "Align to Y axis" when arranging: what it does by default and by the user's choice, and that a long
// object is only turned when it finds a place that way. Before, every long object was turned before
// placing, on every bed-slinger: a lone part printed by object got its seams on another side, and a
// part that fits the bed only as it lay was turned and then left off the plate.

#include <catch2/catch.hpp>

#include "libslic3r/Arrange.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <cmath>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::arrangement;

namespace {

// A2L: 330 x 320 mm, so a part of 322 mm fits along X only.
constexpr double BED_X        = 330.;
constexpr double BED_Y        = 320.;
constexpr double CLEARANCE_MM = 73.;

ArrangePolygon rect(double w_mm, double h_mm, double rotation = 0.)
{
    ArrangePolygon ap;
    Polygon        outline;
    outline.points = {Point(0, 0), Point(scaled(w_mm), 0), Point(scaled(w_mm), scaled(h_mm)), Point(0, scaled(h_mm))};
    ap.poly        = ExPolygon(outline);
    ap.rotation    = rotation;
    ap.brim_width  = 1.;
    ap.height      = 20.;
    ap.extrude_ids = {1};
    return ap;
}

DynamicPrintConfig printer(double bed_x, double bed_y, PrinterStructure structure = psI3)
{
    DynamicPrintConfig c;
    c.set_key_value("printable_area", new ConfigOptionPoints{Vec2d(0, 0), Vec2d(bed_x, 0), Vec2d(bed_x, bed_y), Vec2d(0, bed_y)});
    c.set_key_value("printer_structure", new ConfigOptionEnum<PrinterStructure>(structure));
    return c;
}

// Arranges the way the arrange job and the command line do it.
ArrangeParams arrange_as_job(ArrangePolygons &items, ArrangePolygons fixed, const DynamicPrintConfig &cfg, bool by_object,
                             std::optional<bool> choice = {}, bool auto_rotate = false)
{
    ArrangeParams p;
    p.parallel                = false;
    p.is_seq_print            = by_object;
    p.allow_rotations         = auto_rotate;
    p.clearance_radius        = float(CLEARANCE_MM);
    p.clearance_height_to_rod = 25.f;
    p.clearance_height_to_lid = 325.f;
    p.nozzle_height           = 4.76f;
    p.printable_height        = 325.f;
    if (by_object)
        p.bed_shrink_x = p.bed_shrink_y = BED_SHRINK_SEQ_PRINT;
    p.align_to_y_axis = resolve_align_to_y(choice, is_bed_slinger(cfg), by_object, auto_rotate);

    update_arrange_params(p, &cfg, items);
    update_selected_items_inflation(items, &cfg, p);
    update_unselected_items_inflation(fixed, &cfg, p);
    update_selected_items_axis_align(items, &cfg, p);
    arrange(items, fixed, get_shrink_bedpts(&cfg, p), p);
    return p;
}

bool lies_along_x(const ArrangePolygon &ap)
{
    const Point size = ap.transformed_poly().contour.bounding_box().size();
    return size.x() > size.y();
}

// Every object is on the first bed, wholly on it, and no two come closer than gap_mm.
void check_placed_apart(const ArrangePolygons &items, const DynamicPrintConfig &cfg, double gap_mm)
{
    BoundingBox bed(get_bed_shape(cfg));
    bed.offset(scaled(0.01));
    ExPolygons grown;
    for (const ArrangePolygon &ap : items) {
        REQUIRE(ap.bed_idx == 0);
        CHECK(bed.contains(ap.transformed_poly().contour.bounding_box()));
        append(grown, offset_ex(ap.transformed_poly(), float(scale_(gap_mm / 2. - 0.01))));
    }
    for (size_t i = 0; i < grown.size(); ++i)
        for (size_t j = i + 1; j < grown.size(); ++j) {
            INFO("objects " << i << " and " << j);
            CHECK(intersection_ex(ExPolygons{grown[i]}, ExPolygons{grown[j]}).empty());
        }
}

} // namespace

TEST_CASE("Align to Y: the default and the user's choice", "[Arrange][AlignToYAxis]")
{
    const std::optional<bool> none;
    SECTION("without a choice only a bed-slinger printing by layer aligns, and only where it packs better") {
        CHECK(resolve_align_to_y(none, true, false, false) == AlignToY::IfBetter);
        CHECK(resolve_align_to_y(none, true, true, false) == AlignToY::Off);
        CHECK(resolve_align_to_y(none, false, false, false) == AlignToY::Off);
        CHECK(resolve_align_to_y(none, false, true, false) == AlignToY::Off);
    }
    SECTION("a choice wins on every printer and in both sequences") {
        for (bool bed_slinger : {false, true})
            for (bool by_object : {false, true}) {
                CHECK(resolve_align_to_y(true, bed_slinger, by_object, false) == AlignToY::Prefer);
                CHECK(resolve_align_to_y(false, bed_slinger, by_object, false) == AlignToY::Off);
            }
    }
    SECTION("auto-rotate switches it off, whatever was chosen") {
        for (const std::optional<bool> &choice : {none, std::optional<bool>(true), std::optional<bool>(false)})
            CHECK(resolve_align_to_y(choice, true, false, true) == AlignToY::Off);
    }
    SECTION("the choices of the two kinds of printer and of the print modes are kept apart") {
        std::set<std::string> keys;
        for (bool bed_slinger : {false, true})
            for (const char *mode : {"_fff", "_fff_seq_print", "_sla"})
                keys.insert(align_to_y_config_key(bed_slinger, mode));
        CHECK(keys.size() == 6);
    }
    SECTION("which printer is a bed-slinger") {
        CHECK(is_bed_slinger(printer(BED_X, BED_Y, psI3)));
        CHECK_FALSE(is_bed_slinger(printer(BED_X, BED_Y, psCoreXY)));
        CHECK_FALSE(is_bed_slinger(DynamicPrintConfig()));
    }
}

TEST_CASE("Align to Y: by object on a bed-slinger nothing is turned by default", "[Arrange][AlignToYAxis]")
{
    const DynamicPrintConfig cfg = printer(BED_X, BED_Y);
    for (double turn : {0., 0.3}) {
        INFO("turn " << turn);
        ArrangePolygons lone = {rect(120., 20., turn)};
        arrange_as_job(lone, {}, cfg, true);
        CHECK(lone[0].rotation == Approx(turn).margin(1e-9));
        check_placed_apart(lone, cfg, 0.);

        ArrangePolygons pair = {rect(120., 20., turn), rect(120., 20., turn)};
        arrange_as_job(pair, {}, cfg, true);
        for (const ArrangePolygon &ap : pair)
            CHECK(ap.rotation == Approx(turn).margin(1e-9));
        check_placed_apart(pair, cfg, CLEARANCE_MM);
    }
}

TEST_CASE("Align to Y: a part that fits only as it lies is placed that way", "[Arrange][AlignToYAxis]")
{
    const DynamicPrintConfig cfg = printer(BED_X, BED_Y);
    // By object the arrange keeps 5 mm to the bed's edges.
    for (bool by_object : {false, true})
        for (const std::optional<bool> &choice : {std::optional<bool>(), std::optional<bool>(true)}) {
            INFO("by object " << by_object << ", ticked " << choice.has_value());
            ArrangePolygons items = {rect(by_object ? 315. : 322., 30.)};
            arrange_as_job(items, {}, cfg, by_object, choice);
            CHECK(items[0].rotation == Approx(0.).margin(1e-9));
            check_placed_apart(items, cfg, 0.);
        }
}

TEST_CASE("Align to Y: a part that fits only along Y is turned", "[Arrange][AlignToYAxis]")
{
    const DynamicPrintConfig cfg = printer(BED_Y, BED_X);
    for (const std::optional<bool> &choice : {std::optional<bool>(), std::optional<bool>(true)}) {
        INFO("ticked " << choice.has_value());
        ArrangePolygons items = {rect(322., 30.)};
        arrange_as_job(items, {}, cfg, false, choice);
        CHECK_FALSE(lies_along_x(items[0]));
        check_placed_apart(items, cfg, 0.);
    }
}

TEST_CASE("Align to Y: the default turns a part by layer only for a better place", "[Arrange][AlignToYAxis]")
{
    const DynamicPrintConfig cfg = printer(BED_X, BED_Y);

    SECTION("a lone part stays as it is") {
        ArrangePolygons items = {rect(120., 20.)};
        arrange_as_job(items, {}, cfg, false);
        CHECK(items[0].rotation == Approx(0.).margin(1e-9));
        check_placed_apart(items, cfg, 0.);
    }
    SECTION("also when the corner it is first tried in is taken") {
        ArrangePolygon zone = rect(60., 60.);
        zone.translation    = {scaled(BED_X - 60.), scaled(BED_Y - 60.)};
        zone.is_virt_object = true;
        zone.bed_idx        = 0;
        ArrangePolygons items = {rect(120., 20.)};
        arrange_as_job(items, {zone}, cfg, false);
        CHECK(items[0].rotation == Approx(0.).margin(1e-9));
        check_placed_apart(items, cfg, 0.);
        CHECK(intersection_ex(ExPolygons{items[0].transformed_poly()}, ExPolygons{zone.transformed_poly()}).empty());
    }
    SECTION("alike parts lying the same way stay as they are") {
        ArrangePolygons items(4, rect(120., 20.));
        arrange_as_job(items, {}, cfg, false);
        for (const ArrangePolygon &ap : items)
            CHECK(ap.rotation == Approx(0.).margin(1e-9));
        check_placed_apart(items, cfg, 0.);
    }
    SECTION("a part lying across a longer one that stands along Y is laid beside it") {
        ArrangePolygons items = {rect(20., 200.), rect(120., 20.)};
        arrange_as_job(items, {}, cfg, false);
        CHECK(items[0].rotation == Approx(0.).margin(1e-9));
        CHECK_FALSE(lies_along_x(items[1]));
        check_placed_apart(items, cfg, 0.);
    }
}

TEST_CASE("Align to Y: ticked, long parts are laid along Y whenever they find a place so", "[Arrange][AlignToYAxis]")
{
    const DynamicPrintConfig cfg = printer(BED_X, BED_Y);

    SECTION("a lone part and several, in both sequences") {
        for (bool by_object : {false, true})
            for (size_t n : {size_t(1), size_t(2)}) {
                INFO("by object " << by_object << ", parts " << n);
                ArrangePolygons items(n, rect(120., 20.));
                arrange_as_job(items, {}, cfg, by_object, true);
                for (const ArrangePolygon &ap : items)
                    CHECK(ap.rotation == Approx(PI / 2.).margin(1e-6));
                check_placed_apart(items, cfg, by_object ? CLEARANCE_MM : 0.);
            }
    }
    SECTION("on a printer that is not a bed-slinger too") {
        ArrangePolygons items = {rect(120., 20.)};
        arrange_as_job(items, {}, printer(256., 256., psCoreXY), false, true);
        CHECK_FALSE(lies_along_x(items[0]));
    }
    SECTION("the smaller of the two turns is taken") {
        // 10 degrees short of lying along Y: turned by 10 degrees, not by 170 the other way.
        const double    turn  = PI / 2. + PI / 18.;
        ArrangePolygons items = {rect(120., 20., turn)};
        arrange_as_job(items, {}, cfg, false, true);
        CHECK(items[0].rotation == Approx(PI / 2.).margin(1e-3));
    }
    SECTION("a part along Y and one without a long side are left alone") {
        ArrangePolygons items = {rect(20., 120.), rect(50., 45.)};
        arrange_as_job(items, {}, cfg, false, true);
        for (const ArrangePolygon &ap : items)
            CHECK(ap.rotation == Approx(0.).margin(1e-9));
        check_placed_apart(items, cfg, 0.);
    }
    SECTION("where only a flat strip of the bed is free, the part keeps its angle") {
        ArrangePolygon block = rect(BED_X, BED_Y - 60.);
        block.translation    = {0, scaled(60.)};
        block.bed_idx        = 0;
        ArrangePolygons items = {rect(120., 20.)};
        arrange_as_job(items, {block}, cfg, false, true);
        CHECK(items[0].rotation == Approx(0.).margin(1e-9));
        check_placed_apart(items, cfg, 0.);
        CHECK(intersection_ex(ExPolygons{items[0].transformed_poly()}, ExPolygons{block.transformed_poly()}).empty());
    }
}

TEST_CASE("Align to Y: unticked, nothing is turned", "[Arrange][AlignToYAxis]")
{
    ArrangePolygons items = {rect(20., 200.), rect(120., 20.)};
    arrange_as_job(items, {}, printer(BED_X, BED_Y), false, false);
    for (const ArrangePolygon &ap : items)
        CHECK(ap.rotation == Approx(0.).margin(1e-9));
}

TEST_CASE("Align to Y: a part that fits in no way keeps its angle", "[Arrange][AlignToYAxis]")
{
    ArrangePolygons items = {rect(400., 30.)};
    arrange_as_job(items, {}, printer(BED_X, BED_Y), false, true);
    CHECK(items[0].bed_idx == UNARRANGED);
    CHECK(items[0].rotation == Approx(0.).margin(1e-9));
}

TEST_CASE("Align to Y: auto-rotate keeps the angles to itself", "[Arrange][AlignToYAxis]")
{
    const DynamicPrintConfig cfg = printer(BED_X, BED_Y);
    ArrangePolygons ticked(3, rect(120., 20.)), unticked(3, rect(120., 20.));
    arrange_as_job(ticked, {}, cfg, false, true, true);
    arrange_as_job(unticked, {}, cfg, false, false, true);
    for (size_t i = 0; i < ticked.size(); ++i) {
        CHECK(ticked[i].rotation == Approx(unticked[i].rotation).margin(1e-9));
        CHECK(ticked[i].translation == unticked[i].translation);
    }
}
