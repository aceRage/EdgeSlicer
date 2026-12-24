// EDGE (consistent layer time PR 10, tests/design_consistent_layer_time.md 6.7, path 1): the slice-time plan of extra
// sparse infill on short layers, on its own (model layers), the per-region override group_fills() applies, and the claim
// the line multiplier rests on: more lines on the same centres.
#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <random>
#include <vector>

#include "libslic3r/ConsistentLayerTimeInfill.hpp"
#include "libslic3r/Fill/FillBase.hpp"
#include "libslic3r/Line.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Surface.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

ConsistentLayerTimeInfillLayer layer(double t_layer, double t_sparse, bool controlled = true)
{
    ConsistentLayerTimeInfillLayer l;
    l.controlled = controlled;
    l.t_layer    = t_layer;
    l.t_sparse   = t_sparse;
    return l;
}

ConsistentLayerTimeInfillParams params(double target, int max_lines, double max_density = 0.)
{
    ConsistentLayerTimeInfillParams p;
    p.target       = target;
    p.tolerance    = 2.;
    p.reserve      = 3.;
    p.base_lines   = 1;
    p.max_lines    = max_lines;
    p.base_density = 0.15;
    p.max_density  = max_density;
    p.min_run      = 3;
    return p;
}

double aim(const ConsistentLayerTimeInfillParams &p) { return p.target - p.reserve - 0.5 * p.tolerance; }

} // namespace

TEST_CASE("The infill plan gives short layers the most lines that stay under the aim", "[ConsistentLayerTime][Infill]")
{
    // Target 20, reserve 3, tolerance 2: aim 16 s. A run of identical layers, so the run rule never drops a raise.
    const ConsistentLayerTimeInfillParams p = params(20., 4);
    REQUIRE_THAT(aim(p), WithinAbs(16., 1e-9));

    SECTION("10 s with 2 s of infill: 4 lines = 16 s") {
        const auto plan = plan_consistent_layer_time_infill(std::vector<ConsistentLayerTimeInfillLayer>(6, layer(10., 2.)), p);
        for (const auto &c : plan) {
            CHECK(c.lines == 4);
            CHECK_THAT(c.t_pred, WithinAbs(16., 1e-9));
        }
    }
    SECTION("12 s with 2 s of infill: 3 lines = 16 s") {
        const auto plan = plan_consistent_layer_time_infill(std::vector<ConsistentLayerTimeInfillLayer>(6, layer(12., 2.)), p);
        for (const auto &c : plan)
            CHECK(c.lines == 3);
    }
    SECTION("15 s with 2 s of infill: one more line would pass the aim") {
        const auto plan = plan_consistent_layer_time_infill(std::vector<ConsistentLayerTimeInfillLayer>(6, layer(15., 2.)), p);
        for (const auto &c : plan) {
            CHECK(c.lines == 1);
            CHECK_THAT(c.density, WithinAbs(0.15, 1e-12));
        }
    }
    SECTION("Long layers, layers without infill and layers the mode does not control keep their infill") {
        std::vector<ConsistentLayerTimeInfillLayer> layers(3, layer(30., 5.));
        for (int i = 0; i < 3; ++i) layers.push_back(layer(5., 0.));
        for (int i = 0; i < 3; ++i) layers.push_back(layer(5., 2., false));
        for (const auto &c : plan_consistent_layer_time_infill(layers, p))
            CHECK(c.lines == 1);
    }
    SECTION("No target (automatic): nothing") {
        for (const auto &c : plan_consistent_layer_time_infill(std::vector<ConsistentLayerTimeInfillLayer>(6, layer(5., 2.)), params(0., 4)))
            CHECK(c.lines == 1);
    }
    SECTION("The effective density stays under the cap") {
        // 15 % x 5 lines = 75 %, at most 90 %: fine; at 30 % base only 3 lines fit.
        ConsistentLayerTimeInfillParams q = params(60., 5);
        q.base_density = 0.30;
        for (const auto &c : plan_consistent_layer_time_infill(std::vector<ConsistentLayerTimeInfillLayer>(6, layer(5., 2.)), q))
            CHECK(c.lines == 3);
    }
}

TEST_CASE("The infill plan changes the structure gradually and never over the aim", "[ConsistentLayerTime][Infill]")
{
    std::mt19937                           rng(20261218);
    std::uniform_real_distribution<double> t_layer(2., 25.), share(0., 0.6);
    for (int round = 0; round < 50; ++round) {
        std::vector<ConsistentLayerTimeInfillLayer> layers;
        for (int i = 0; i < 80; ++i) {
            const double t = t_layer(rng);
            layers.push_back(layer(t, t * share(rng), i >= 2));
        }
        const ConsistentLayerTimeInfillParams p    = params(18., 5, 0.40);
        const auto                            plan = plan_consistent_layer_time_infill(layers, p);
        REQUIRE(plan.size() == layers.size());
        for (size_t i = 0; i < plan.size(); ++i) {
            INFO("round " << round << " layer " << i);
            // Only raises, and only on short layers; never above the aim.
            CHECK(plan[i].lines >= 1);
            CHECK(plan[i].density >= 0.15 - 1e-12);
            if (plan[i].lines > 1 || plan[i].density > 0.15 + 1e-9) {
                CHECK(layers[i].controlled);
                CHECK(plan[i].t_pred <= aim(p) + 1e-9);
            }
            CHECK(plan[i].density * plan[i].lines <= 0.9 + 1e-9);
            // Whole percents.
            CHECK_THAT(plan[i].density * 100., WithinAbs(std::round(plan[i].density * 100.), 1e-6));
            if (i > 0) {
                CHECK(std::abs(plan[i].lines - plan[i - 1].lines) <= 1);
                CHECK(std::abs(plan[i].density - plan[i - 1].density) <= 0.05 + 1e-9);
            }
        }
        // No raise shorter than 3 layers between lower neighbours.
        for (size_t i = 0; i < plan.size();) {
            size_t j = i;
            while (j + 1 < plan.size() && plan[j + 1].lines == plan[i].lines)
                ++j;
            if (i > 0 && j + 1 < plan.size() && plan[i].lines > plan[i - 1].lines && plan[i].lines > plan[j + 1].lines) {
                INFO("round " << round << " run " << i << ".." << j);
                CHECK(j - i + 1 >= 3);
            }
            i = j + 1;
        }
    }
}

TEST_CASE("The infill plan raises the density only after the lines and only when allowed", "[ConsistentLayerTime][Infill]")
{
    // 13 s with 2 s of infill, aim 16 s: 2 lines (15 s), then density for the last second: 15 % x 16/15... rounded down.
    const std::vector<ConsistentLayerTimeInfillLayer> layers(8, layer(13., 2.));
    SECTION("Density off") {
        for (const auto &c : plan_consistent_layer_time_infill(layers, params(20., 2)))
            CHECK_THAT(c.density, WithinAbs(0.15, 1e-12));
    }
    SECTION("Density up to 40 %") {
        for (const auto &c : plan_consistent_layer_time_infill(layers, params(20., 2, 0.40))) {
            CHECK(c.lines == 2);
            // need = 0.15 x (16 - 13 + 2) / (2 x 2) = 0.1875 -> 18 %
            CHECK_THAT(c.density, WithinAbs(0.18, 1e-9));
            CHECK(c.t_pred <= 16. + 1e-9);
        }
    }
    SECTION("The step limit from a base layer") {
        std::vector<ConsistentLayerTimeInfillLayer> ramp(2, layer(30., 5.));
        for (int i = 0; i < 10; ++i) ramp.push_back(layer(5., 2.));
        const auto plan = plan_consistent_layer_time_infill(ramp, params(20., 1, 0.60));
        CHECK_THAT(plan[1].density, WithinAbs(0.15, 1e-12));
        CHECK_THAT(plan[2].density, WithinAbs(0.20, 1e-9));
        CHECK_THAT(plan[3].density, WithinAbs(0.25, 1e-9));
    }
}

TEST_CASE("The layer's infill choice scales the density with the lines", "[ConsistentLayerTime][Infill]")
{
    PrintRegionConfig region;
    region.fill_multiline.value = 1;
    int   multiline = 1;
    float density   = 15.f;
    consistent_layer_time_infill_override(region, 3, 0.f, multiline, density);
    CHECK(multiline == 3);
    CHECK_THAT(density, WithinAbs(45., 1e-4));

    multiline = 1;
    density   = 15.f;
    consistent_layer_time_infill_override(region, 0, 25.f, multiline, density);
    CHECK(multiline == 1);
    CHECK_THAT(density, WithinAbs(25., 1e-4));

    region.fill_multiline.value = 2;
    multiline = 2;
    density   = 15.f;
    consistent_layer_time_infill_override(region, 4, 20.f, multiline, density);
    CHECK(multiline == 4);
    CHECK_THAT(density, WithinAbs(40., 1e-4));

    CHECK(consistent_layer_time_infill_lines_pattern(ipGyroid));
    CHECK(consistent_layer_time_infill_lines_pattern(ipRectilinear));
    CHECK_FALSE(consistent_layer_time_infill_lines_pattern(ipAdaptiveCubic));
    CHECK_FALSE(consistent_layer_time_infill_lines_pattern(ipLightning));
    CHECK_FALSE(consistent_layer_time_infill_lines_pattern(ipZigZag));
    CHECK(consistent_layer_time_infill_density_pattern(ipRectilinear));
    CHECK_FALSE(consistent_layer_time_infill_density_pattern(ipGrid));
    CHECK_FALSE(consistent_layer_time_infill_density_pattern(ipGyroid));
}

namespace {

using InfillBlock = ConsistentLayerTimeInfillBlock;

DynamicPrintConfig process(const std::string &pattern, const std::string &rotation_template = "")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "consistent_layer_time", "1" },
        { "consistent_layer_time_target", "20" },
        { "sparse_infill_pattern", pattern },
        { "sparse_infill_density", "15%" },
        { "sparse_infill_rotate_template", rotation_template },
    });
    return config;
}

std::string notice(const DynamicPrintConfig &config, bool want_lines, bool want_density)
{
    return consistent_layer_time_infill_region_notice(config, want_lines, want_density).text;
}

} // namespace

TEST_CASE("The infill notice names the pattern and the way out", "[ConsistentLayerTime][Infill]")
{
    SECTION("A pattern that takes lines only") {
        CHECK(notice(process("crosshatch"), false, true) ==
              "Cross Hatch can't change density per layer. Raise \"Up to this many infill lines\" instead.");
        CHECK(notice(process("tri-hexagon"), false, true) ==
              "Tri-hexagon can't change density per layer. Raise \"Up to this many infill lines\" instead.");
        CHECK(consistent_layer_time_infill_region_notice(process("crosshatch"), false, true).opt_key ==
              "consistent_layer_time_infill_lines_max");
        // The extra lines act: the density field is greyed on the page and says why there.
        CHECK(notice(process("crosshatch"), true, true).empty());
        CHECK(notice(process("crosshatch"), true, false).empty());
    }
    SECTION("A pattern that takes density only") {
        CHECK(notice(process("line"), true, false) == "Line takes no extra lines. Raise \"Up to this infill density\" instead.");
        CHECK(consistent_layer_time_infill_region_notice(process("line"), true, false).opt_key ==
              "consistent_layer_time_infill_density_max");
        CHECK(notice(process("line"), true, true).empty());
        CHECK(notice(process("line"), false, true).empty());
    }
    SECTION("A pattern that takes both") {
        CHECK(notice(process("rectilinear"), true, false).empty());
        CHECK(notice(process("rectilinear"), false, true).empty());
        CHECK(notice(process("rectilinear"), true, true).empty());
    }
    SECTION("A pattern that takes neither") {
        const std::string neither = "Zig Zag takes neither extra lines nor a higher density. Use Cross Hatch for lines, or Rectilinear for both.";
        CHECK(notice(process("zigzag"), true, false) == neither);
        CHECK(notice(process("zigzag"), false, true) == neither);
        CHECK(notice(process("zigzag"), true, true) == neither);
        CHECK(notice(process("zigzag", "45,90"), true, true) ==
              "Zig Zag takes neither extra lines nor a higher density. Use Cross Hatch for lines, or Rectilinear without the rotation "
              "template for both.");
        CHECK(consistent_layer_time_infill_region_notice(process("zigzag"), true, true).opt_key == "sparse_infill_pattern");
    }
    SECTION("A rotation template") {
        CHECK(notice(process("rectilinear", "45,90"), false, true) ==
              "Rectilinear with a rotation template can't change density per layer. Raise \"Up to this many infill lines\" instead.");
        CHECK(notice(process("rectilinear", "45,90"), true, true).empty());
        CHECK(notice(process("line", "45,90"), true, true) ==
              "Line with a rotation template takes neither extra lines nor a higher density. Remove the template for density, or use "
              "Cross Hatch for lines.");
        CHECK(notice(process("crosshatch", "45,90"), false, true) ==
              "Cross Hatch can't change density per layer. Raise \"Up to this many infill lines\" instead.");
    }
    SECTION("Nothing asked for") {
        CHECK(notice(process("zigzag"), false, false).empty());
    }
    SECTION("What stops both, whatever the pattern") {
        DynamicPrintConfig config = process("rectilinear");
        config.set_deserialize_strict({ { "infill_combination", "1" } });
        CHECK(notice(config, true, true) ==
              "Short layers get no extra infill with \"Infill combination\" on. Turn it off to use the extra infill.");
        config = process("gyroid");
        config.set_deserialize_strict({ { "adaptive_infill_mode", "distance_warp" } });
        CHECK(notice(config, true, false) ==
              "Short layers get no extra infill with \"Adaptive density\" on. Turn it off to use the extra infill.");
        // The mode is hidden, and does nothing, on a pattern that is not graded.
        config.set_deserialize_strict({ { "sparse_infill_pattern", "grid" } });
        CHECK(notice(config, true, false).empty());
        config = process("grid");
        config.set_deserialize_strict({ { "sparse_infill_density", "100%" } });
        CHECK(notice(config, true, false) == "Short layers get no extra infill: the sparse infill is already solid.");
        config.set_deserialize_strict({ { "sparse_infill_density", "0%" } });
        CHECK(notice(config, true, false) == "Short layers get no extra infill: the object has no sparse infill.");
    }
}

TEST_CASE("The Process page greys the infill range by the pattern", "[ConsistentLayerTime][Infill]")
{
    const auto page = [](const DynamicPrintConfig &config, const Model *model = nullptr, const std::vector<const DynamicPrintConfig *> &plates = {}) {
        return consistent_layer_time_infill_page_blocks(config, model, plates);
    };
    const auto note = [](const ConsistentLayerTimeInfillBlock block, bool density, InfillPattern pattern) {
        return consistent_layer_time_infill_field_note(block, density, pattern);
    };

    SECTION("By the process's own infill") {
        CHECK(page(process("crosshatch")).lines == InfillBlock::None);
        CHECK(page(process("crosshatch")).density == InfillBlock::Pattern);
        CHECK(page(process("line")).lines == InfillBlock::Pattern);
        CHECK(page(process("line")).density == InfillBlock::None);
        CHECK(page(process("rectilinear")).lines == InfillBlock::None);
        CHECK(page(process("rectilinear")).density == InfillBlock::None);
        CHECK(page(process("rectilinear", "45,90")).lines == InfillBlock::None);
        CHECK(page(process("rectilinear", "45,90")).density == InfillBlock::RotationTemplate);
        CHECK(page(process("lightning")).lines == InfillBlock::Pattern);
        CHECK(page(process("lightning")).density == InfillBlock::Pattern);
    }
    SECTION("The notes") {
        CHECK(note(InfillBlock::Pattern, true, ipCrossHatch) == "Greyed out: Cross Hatch can't change density per layer.");
        CHECK(note(InfillBlock::Pattern, false, ipLine) == "Greyed out: Line takes no extra lines.");
        CHECK(note(InfillBlock::RotationTemplate, true, ipRectilinear) ==
              "Greyed out: the density can't change per layer with a rotation template.");
        CHECK(note(InfillBlock::NoTarget, true, ipRectilinear) == "Greyed out: it needs a \"Target layer time\" above 0.");
        CHECK(note(InfillBlock::None, true, ipRectilinear).empty());
    }
    SECTION("Both where the feature cannot work") {
        const auto both = [&page](std::initializer_list<ConfigBase::SetDeserializeItem> items) {
            DynamicPrintConfig config = process("rectilinear");
            config.set_deserialize_strict(items);
            const ConsistentLayerTimeInfillBlocks blocks = page(config);
            CHECK(blocks.lines == blocks.density);
            return blocks.lines;
        };
        CHECK(both({ { "consistent_layer_time_target", "0" } }) == InfillBlock::NoTarget);
        CHECK(both({ { "consistent_layer_time", "0" } }) == InfillBlock::Off);
        CHECK(both({ { "spiral_mode", "1" } }) == InfillBlock::SpiralVase);
        CHECK(both({ { "print_sequence", "by object" } }) == InfillBlock::ByObject);
        CHECK(both({ { "infill_combination", "1" } }) == InfillBlock::InfillCombination);
        CHECK(both({ { "sparse_infill_density", "0%" } }) == InfillBlock::NoSparseInfill);
        CHECK(both({ { "sparse_infill_density", "100%" } }) == InfillBlock::SolidInfill);
    }
    SECTION("A plate with its own print sequence or without spiral vase keeps the fields usable") {
        DynamicPrintConfig config = process("rectilinear"), plate, other;
        config.set_deserialize_strict({ { "print_sequence", "by object" } });
        plate.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByLayer));
        other.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByDefault));
        CHECK(page(config, nullptr, { &other, nullptr }).lines == InfillBlock::ByObject);
        CHECK(page(config, nullptr, { &other, &plate }).lines == InfillBlock::None);
        // The target stays needed there.
        config.set_deserialize_strict({ { "consistent_layer_time_target", "0" } });
        CHECK(page(config, nullptr, { &plate }).lines != InfillBlock::None);
        config = process("rectilinear");
        config.set_deserialize_strict({ { "spiral_mode", "1" } });
        DynamicPrintConfig no_vase;
        no_vase.set_key_value("spiral_mode", new ConfigOptionBool(false));
        CHECK(page(config, nullptr, { &no_vase }).density == InfillBlock::None);
    }
    SECTION("An object, a part or a height range that can use a field keeps it usable") {
        const DynamicPrintConfig config = process("crosshatch");
        Model        model;
        ModelObject *plain  = model.add_object();
        ModelObject *object = model.add_object();
        plain->add_volume(make_cube(10., 10., 10.));
        ModelVolume *part = object->add_volume(make_cube(10., 10., 10.));
        CHECK(page(config, &model).density == InfillBlock::Pattern);

        object->config.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipRectilinear));
        CHECK(page(config, &model).density == InfillBlock::None);
        CHECK(page(config, &model).lines == InfillBlock::None);
        // The part's own settings count on top of the object's.
        object->config.set_key_value("sparse_infill_rotate_template", new ConfigOptionString("45,90"));
        CHECK(page(config, &model).density == InfillBlock::Pattern);
        part->config.set_key_value("sparse_infill_rotate_template", new ConfigOptionString(""));
        CHECK(page(config, &model).density == InfillBlock::None);

        object->config.reset();
        part->config.reset();
        CHECK(page(config, &model).density == InfillBlock::Pattern);
        object->layer_config_ranges[{ 2., 5. }].set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipLine));
        CHECK(page(config, &model).density == InfillBlock::None);

        // An object cannot take a field away from the process: an own pattern that takes neither changes nothing.
        object->layer_config_ranges.clear();
        object->config.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipLightning));
        CHECK(page(config, &model).lines == InfillBlock::None);
        // Nor does one make up for a missing target.
        DynamicPrintConfig automatic = config;
        automatic.set_deserialize_strict({ { "consistent_layer_time_target", "0" } });
        object->config.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipRectilinear));
        CHECK(page(automatic, &model).density == InfillBlock::NoTarget);
    }
}

TEST_CASE("Every pattern: the page and the notice agree", "[ConsistentLayerTime][Infill]")
{
    const ConfigOptionDef *def = print_config_def.get("sparse_infill_pattern");
    REQUIRE(def != nullptr);
    for (const std::string &pattern : def->enum_values)
        for (const std::string rotation_template : { "", "45,90" }) {
            INFO(pattern << " template '" << rotation_template << "'");
            const DynamicPrintConfig config = process(pattern, rotation_template);
            PrintRegionConfig        region;
            region.apply(config, true);
            const ConsistentLayerTimeInfillBlocks page = consistent_layer_time_infill_page_blocks(config, nullptr, {});
            const auto silent = [&region](bool lines, bool density) {
                return consistent_layer_time_infill_region_notice(region, lines, density).text.empty();
            };
            CHECK(silent(true, false) == (page.lines == InfillBlock::None));
            CHECK(silent(false, true) == (page.density == InfillBlock::None));
            CHECK(silent(true, true) == (page.lines == InfillBlock::None || page.density == InfillBlock::None));
            // Every greyed field says why.
            const InfillPattern p = region.sparse_infill_pattern.value;
            CHECK(consistent_layer_time_infill_field_note(page.lines, false, p).empty() == (page.lines == InfillBlock::None));
            CHECK(consistent_layer_time_infill_field_note(page.density, true, p).empty() == (page.density == InfillBlock::None));
        }
}

namespace {

Polylines fill_square(InfillPattern pattern, int multiline, float density)
{
    const ExPolygon square(Polygon{ Point::new_scale(0, 0), Point::new_scale(40, 0), Point::new_scale(40, 40), Point::new_scale(0, 40) });
    std::unique_ptr<Fill> filler(Fill::new_from_type(pattern));
    filler->bounding_box = get_extents(square.contour);
    filler->angle        = 0;
    filler->spacing      = 0.45;
    filler->layer_id     = 10;
    filler->z            = 2.;
    FillParams fp;
    fp.density   = density;
    fp.multiline = multiline;
    fp.dont_adjust = true;
    Surface surface(stInternal, square);
    return filler->fill_surface(&surface, fp);
}

double length_mm(const Polylines &polylines)
{
    double l = 0.;
    for (const Polyline &p : polylines)
        l += unscale<double>(p.length());
    return l;
}

} // namespace

TEST_CASE("Twice the lines at twice the density print on the same centres", "[ConsistentLayerTime][Infill][Fill]")
{
    // The claim the line multiplier rests on (design D16): EdgeSlicer's multiline infill keeps the amount of infill, so
    // the layer's choice doubles the density with the lines; then the cells keep their size and every line of the
    // single-line infill has its copies beside it, half a spacing to each side.
    for (InfillPattern pattern : { ipRectilinear, ipGrid, ipGyroid }) {
        DYNAMIC_SECTION("pattern " << int(pattern)) {
            const Polylines one = fill_square(pattern, 1, 0.15f);
            const Polylines two = fill_square(pattern, 2, 0.30f);
            const Polylines two_plain = fill_square(pattern, 2, 0.15f);
            REQUIRE(!one.empty());
            REQUIRE(!two.empty());
            const double l1 = length_mm(one), l2 = length_mm(two), l2_plain = length_mm(two_plain);
            INFO("lengths " << l1 << " " << l2 << " " << l2_plain);
            // Multiline on its own keeps about the amount (the gyroid's copies along its curves add some); with the
            // density it doubles it.
            CHECK(l2_plain < (pattern == ipGyroid ? 1.6 : 1.25) * l1);
            CHECK(l2 > 1.7 * l1);
            CHECK(l2 < 2.3 * l1);
            if (pattern == ipGyroid)
                continue; // a curve: its copies are offset sideways along the normal; the amount check is enough
            // Every long straight segment of the single-line infill has a copy half a spacing away.
            Lines lines_two;
            for (const Polyline &p : two)
                append(lines_two, p.lines());
            int checked = 0, matched = 0;
            for (const Polyline &p : one)
                for (const Line &l : p.lines()) {
                    if (unscale<double>(l.length()) < 10.)
                        continue;
                    const Point mid = l.midpoint();
                    double      best = 1e9;
                    for (const Line &m : lines_two)
                        best = std::min(best, unscale<double>(m.distance_to(mid)));
                    ++checked;
                    if (std::abs(best - 0.225) < 0.08)
                        ++matched;
                }
            INFO("checked " << checked << " matched " << matched);
            REQUIRE(checked > 5);
            CHECK(matched >= checked * 9 / 10);
        }
    }
}

TEST_CASE("A filled layer that reads over the aim steps down", "[ConsistentLayerTime][Infill]")
{
    ConsistentLayerTimeInfillParams params;
    params.target           = 20.;
    params.tolerance        = 2.;
    params.reserve          = 3.;
    params.base_lines       = 1;
    params.max_lines        = 3;
    params.base_density     = 0.15;
    params.max_density      = 0.40;
    params.increment_margin = 2.;
    // Aim 16 s.
    REQUIRE(consistent_layer_time_infill_aim(params) == Approx(16.));
    SECTION("Within the aim: kept") {
        int lines = 3; double density = 0.15;
        CHECK_FALSE(consistent_layer_time_infill_step_down(params, 10., 13., lines, density));
        CHECK(lines == 3);
    }
    SECTION("Lines over the aim: fewer lines") {
        // 3 lines measured +4 s (2 s per extra line): 2 lines = 10 + 2 x 2 = 14 s.
        int lines = 3; double density = 0.15;
        CHECK(consistent_layer_time_infill_step_down(params, 10., 14., lines, density));
        CHECK(lines == 2);
        CHECK(density == Approx(0.15));
    }
    SECTION("Far over: back to the base") {
        int lines = 3; double density = 0.15;
        CHECK(consistent_layer_time_infill_step_down(params, 10., 25., lines, density));
        CHECK(lines == 1);
    }
    SECTION("Density goes first") {
        // 3 lines at 30 %: scale 6, measured +10 s (2 s per unit). Room 6 s / margin 2 = 1.5 units: scale 2.5, d = 12.5 %
        // -> the base 15 % with 3 lines (scale 3) would be 4 units: too much, so the lines drop as well.
        int lines = 3; double density = 0.30;
        CHECK(consistent_layer_time_infill_step_down(params, 10., 20., lines, density));
        CHECK(density == Approx(0.15));
        CHECK(lines == 2);
    }
    SECTION("Density lowered, lines kept") {
        // 3 lines at 20 %: scale 4, measured +3.5 s (7/6 s per unit). Room 6 s / margin 2: 17 % (scale 3.4,
        // 2 x 7/6 x 2.4 = 5.6 <= 6), the lines kept.
        int lines = 3; double density = 0.20;
        CHECK(consistent_layer_time_infill_step_down(params, 10., 13.5, lines, density));
        CHECK(lines == 3);
        CHECK(density == Approx(0.17));
    }
}
