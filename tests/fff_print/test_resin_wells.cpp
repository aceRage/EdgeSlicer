// Resin wells (libslic3r/ResinWells.hpp): flat areas and recesses made to hold poured resin.

#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/ResinWells.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <vector>

using namespace Slic3r;

namespace {

using Mode = ResinWellMode;

DynamicPrintConfig wells_config(Mode mode, const char *generator = "arachne")
{
    auto config = DynamicPrintConfig::full_print_config();
    REQUIRE(config.opt_enum<Mode>("resin_well_mode") == Mode::Off);
    REQUIRE(config.opt_int("resin_rim_layers") == ResinWells::DEFAULT_DEPTH);
    REQUIRE(config.opt_int("resin_rim_wall_loops") == 0);
    config.set_deserialize_strict({{"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"wall_generator", generator},
                                   {"wall_loops", 2},
                                   {"top_shell_layers", 4},
                                   {"top_shell_thickness", 0.0},
                                   {"bottom_shell_layers", 3},
                                   {"sparse_infill_density", "15%"},
                                   {"elefant_foot_compensation", 0},
                                   {"skirt_loops", 0}});
    config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(mode));
    return config;
}

TriangleMesh box(double x0, double y0, double z0, double x1, double y1, double z1)
{
    TriangleMesh mesh = make_cube(x1 - x0, y1 - y0, z1 - z0);
    mesh.translate(float(x0), float(y0), float(z0));
    return mesh;
}

// A frame, like a letter O.
TriangleMesh letter_o(double x, double y, double z0, double z1, double stroke = 3., double w = 12., double h = 14.)
{
    TriangleMesh mesh = box(x, y, z0, x + stroke, y + h, z1);
    mesh.merge(box(x + w - stroke, y, z0, x + w, y + h, z1));
    mesh.merge(box(x + stroke, y, z0, x + w - stroke, y + stroke, z1));
    mesh.merge(box(x + stroke, y + h - stroke, z0, x + w - stroke, y + h, z1));
    return mesh;
}

// A 40 x 20 x 3 mm plate (layers 0 to 14) with an O raised by 0.8 mm (layers 15 to 18).
TriangleMesh plate() { return box(0, 0, 0, 40, 20, 3); }
TriangleMesh raised_plaque()
{
    TriangleMesh mesh = plate();
    mesh.merge(letter_o(14, 3, 3, 3.8));
    return mesh;
}

struct Sliced
{
    Model              model;
    Print              print;
    DynamicPrintConfig config;

    explicit Sliced(const DynamicPrintConfig &c, const std::vector<TriangleMesh> &meshes, const std::function<void(Model &)> &prepare = {}) : config(c)
    {
        std::vector<TriangleMesh> copy = meshes;
        Test::init_print(std::move(copy), print, model, config);
        if (prepare) {
            prepare(model);
            print.apply(model, config);
        }
    }
    void               process() { print.process(); }
    const PrintObject &object(size_t i = 0) const { return *print.objects()[i]; }
    const Layer       &layer(int i) const { return *object().get_layer(i); }
};

double mm2(const ExPolygons &expolygons)
{
    double a = 0;
    for (const ExPolygon &e : expolygons)
        a += e.area();
    return a * SCALING_FACTOR * SCALING_FACTOR;
}

ExPolygons slices(const Layer &layer, int region) { return to_expolygons(layer.get_region(region)->slices.surfaces); }

size_t loops(const LayerRegion &region)
{
    size_t                          count = 0;
    const ExtrusionEntityCollection flat  = region.perimeters.flatten();
    for (const ExtrusionEntity *e : flat.entities)
        count += e->is_loop() ? 1 : 0;
    return count;
}

bool has_fill(const Layer &layer, ExtrusionRole role)
{
    for (const LayerRegion *region : layer.regions()) {
        const ExtrusionEntityCollection flat = region->fills.flatten();
        for (const ExtrusionEntity *e : flat.entities)
            if (e->role() == role)
                return true;
    }
    return false;
}

// The part of `area` the fill surfaces of `type` cover on the layer.
double covered_by(const Layer &layer, const ExPolygons &area, SurfaceType type)
{
    double sum = 0;
    for (const LayerRegion *region : layer.regions())
        for (const Surface &surface : region->fill_surfaces.surfaces)
            if (surface.surface_type == type)
                sum += mm2(intersection_ex(ExPolygons{surface.expolygon}, area));
    return sum;
}

std::string wells_notice(const PrintObject &object)
{
    for (const PrintStateBase::Warning &w : object.step_state_with_warnings(posEstimateCurledExtrusions).warnings)
        if (w.message_id == int(PrintStateBase::SlicingResinWells))
            return w.message;
    return {};
}

// No spot of a layer belongs to two regions.
void check_no_overlap(const PrintObject &object)
{
    for (const Layer *layer : object.layers())
        for (size_t a = 0; a < layer->region_count(); ++a)
            for (size_t b = a + 1; b < layer->region_count(); ++b) {
                CAPTURE(layer->print_z, a, b);
                CHECK(mm2(opening_ex(intersection_ex(slices(*layer, int(a)), slices(*layer, int(b))), scaled<float>(0.005))) < 0.001);
            }
}

} // namespace

TEST_CASE("Resin wells: closed voids of a stack of outlines", "[ResinWells]")
{
    const auto rect = [](double x0, double y0, double x1, double y1) {
        return Polygon{Point::new_scale(x0, y0), Point::new_scale(x1, y0), Point::new_scale(x1, y1), Point::new_scale(x0, y1)};
    };
    const auto with_holes = [&rect](const std::vector<std::array<double, 4>> &holes) {
        ExPolygon e(rect(0, 0, 40, 20));
        for (const auto &h : holes) {
            Polygon p = rect(h[0], h[1], h[2], h[3]);
            p.reverse();
            e.holes.push_back(p);
        }
        return ExPolygons{e};
    };
    const ExPolygons full = with_holes({});
    const std::array<double, 4> left{2, 2, 18, 18}, right{22, 2, 38, 18}, drain{29, 9, 31, 11};

    SECTION("A recess holds resin, one with a hole in its floor does not")
    {
        const auto air = ResinWells::air_pockets({with_holes({drain}), with_holes({drain}), with_holes({left, right}), with_holes({left, right})});
        REQUIRE(air[3].size() == 2);
        REQUIRE(air[2].size() == 2);
        REQUIRE(air[0].size() == 1);
        for (size_t i = 0; i < air.size(); ++i)
            for (const auto &pocket : air[i]) {
                CAPTURE(i);
                CHECK(pocket.open);
                CHECK(pocket.tight == (pocket.bbox.max.x() < scaled(20.)));
            }
        // The hole and the recess above it are one void.
        const auto body = [&air](size_t i, bool tight) {
            for (const auto &pocket : air[i])
                if (pocket.tight == tight)
                    return pocket.body;
            return -1;
        };
        CHECK(body(3, false) == body(0, false));
        CHECK(body(3, true) != body(3, false));
    }
    SECTION("A closed cavity is out of reach")
    {
        const auto air = ResinWells::air_pockets({full, with_holes({left}), full});
        REQUIRE(air[1].size() == 1);
        CHECK(air[1].front().tight);
        CHECK_FALSE(air[1].front().open);
        CHECK_FALSE(air[1].front().holds_resin());
    }
    SECTION("Slightly different outlines are not steps")
    {
        const std::array<double, 4> shifted{2.007, 2.007, 18.007, 18.007};
        const auto                  air = ResinWells::air_pockets({full, with_holes({left}), with_holes({shifted}), with_holes({left})});
        for (size_t i = 1; i < 4; ++i) {
            REQUIRE(air[i].size() == 1);
            CHECK(air[i].front().holds_resin());
            CHECK(air[i].front().body == air[1].front().body);
        }
    }
}

TEST_CASE("Resin wells: the line about an object", "[ResinWells]")
{
    ResinWellsSummary s;
    CHECK(s.notice().empty());
    s.enabled = true;
    s.made    = 12;
    CHECK(s.notice().empty());
    s.too_narrow = 2;
    s.sloped     = 1;
    CHECK(s.left_out() == 3);
    CHECK(s.notice() == "Resin wells: 12 made, 3 left out (2 too narrow, 1 sloped top).");
    s.zaa_off = s.offset_layers_off = true;
    s.shallower                     = 1;
    CHECK(s.notice() == "Resin wells: 12 made, 3 left out (2 too narrow, 1 sloped top). 1 less deep than set, to keep a solid floor. "
                        "Off for this object: Z contouring, Offset layers.");
    s      = ResinWellsSummary();
    s.vase = s.enabled = true;
    CHECK(s.notice().find("spiral vase") != std::string::npos);
}

TEST_CASE("Resin wells: a lowered top is a pocket with two closed walls and a solid floor", "[ResinWells]")
{
    const char *generator = GENERATE("classic", "arachne");
    const char *shells    = GENERATE("ensure_all", "none");
    const int   own_loops = GENERATE(0, 4);
    CAPTURE(generator, shells, own_loops);
    auto config = wells_config(Mode::LowerHighest, generator);
    config.set_deserialize_strict({{"resin_rim_wall_loops", own_loops},
                                   {"ensure_vertical_shell_thickness", shells},
                                   {"only_one_wall_top", true},
                                   {"ironing_type", "topmost"}});
    Sliced s(config, {make_cube(30, 30, 6)});
    s.process();
    REQUIRE(s.object().layer_count() == 30);
    CHECK(s.object().resin_wells().made == 1);
    CHECK(wells_notice(s.object()).empty());

    const LayerRegion &region = *s.layer(28).get_region(0);
    const coord_t wall = ResinWells::wall_width(region.flow(frExternalPerimeter), region.flow(frPerimeter), own_loops == 0 ? 2 : own_loops);
    const double  side = 30. - 2. * unscaled(wall);
    for (int i = 27; i <= 29; ++i) {
        CAPTURE(i);
        CHECK_THAT(mm2(s.layer(i).resin_wells), Catch::WithinAbs(side * side, 0.05));
        CHECK(loops(*s.layer(i).get_region(0)) == size_t(own_loops == 0 ? 2 : own_loops));
        CHECK_FALSE(has_fill(s.layer(i), erTopSolidInfill));
        CHECK_FALSE(has_fill(s.layer(i), erInternalInfill));
    }
    CHECK(s.layer(26).resin_wells.empty());
    CHECK_THAT(mm2(s.layer(26).resin_well_floors), Catch::WithinAbs(side * side, 0.05));
    CHECK(has_fill(s.layer(26), erTopSolidInfill));
    CHECK(has_fill(s.layer(26), erIroning));
    for (int i = 23; i <= 26; ++i) {
        CAPTURE(i);
        CHECK_FALSE(has_fill(s.layer(i), erInternalInfill));
    }
    CHECK(has_fill(s.layer(22), erInternalInfill));
}

TEST_CASE("Resin wells: outlines that differ a little from layer to layer are one straight wall", "[ResinWells]")
{
    // The owner's badge: its slightly twisted sides move the outline by up to 0.007 mm per layer.
    constexpr int        n = 96;
    indexed_triangle_set its;
    for (int ring = 0; ring < 2; ++ring)
        for (int i = 0; i < n; ++i) {
            const double a = 2. * M_PI * (i + 0.5 * ring) / n;
            its.vertices.emplace_back(float(20. * std::cos(a)), float(20. * std::sin(a)), ring == 0 ? 0.f : 3.f);
        }
    its.vertices.emplace_back(0.f, 0.f, 0.f);
    its.vertices.emplace_back(0.f, 0.f, 3.f);
    for (int i = 0; i < n; ++i) {
        const int j = (i + 1) % n;
        its.indices.emplace_back(i, j, n + j);
        its.indices.emplace_back(i, n + j, n + i);
        its.indices.emplace_back(2 * n, j, i);
        its.indices.emplace_back(2 * n + 1, n + i, n + j);
    }
    Sliced s(wells_config(Mode::LowerHighest, GENERATE("classic", "arachne")), {TriangleMesh(its)});
    s.process();
    REQUIRE(s.object().layer_count() == 15);
    CHECK(s.object().resin_wells().made == 1);
    CHECK(s.object().resin_wells().left_out() == 0);
    for (int i = 12; i <= 14; ++i)
        CHECK(loops(*s.layer(i).get_region(0)) == 2);
}

TEST_CASE("Resin wells: which tops are lowered", "[ResinWells]")
{
    const char *generator = GENERATE("classic", "arachne");
    CAPTURE(generator);
    const auto   letter_top  = [](const Layer &layer) { return mm2(intersection_ex(to_expolygons(layer.get_region(0)->slices.surfaces), ExPolygons{ExPolygon(get_extents(layer.lslices).polygon())})); };
    const double letter_area = 12. * 14. - 6. * 8.;
    SECTION("The backdrop, with the inside of the letter")
    {
        Sliced s(wells_config(Mode::LowerBackdrop, generator), {raised_plaque()});
        s.process();
        REQUIRE(s.object().layer_count() == 19);
        // The pool around the letter, and the one inside it.
        CHECK(s.object().resin_wells().made == 2);
        CHECK(wells_notice(s.object()).empty());
        const LayerRegion &region = *s.layer(14).get_region(0);
        const double wall = unscaled(ResinWells::wall_width(region.flow(frExternalPerimeter), region.flow(frPerimeter), 2));
        const double pool = (40. - 2. * wall) * (20. - 2. * wall) - letter_area;
        for (int i = 12; i <= 14; ++i)
            CHECK_THAT(mm2(s.layer(i).resin_wells), Catch::WithinAbs(pool, 0.1));
        // The letter is untouched. Its inside is a recess of its own above the backdrop.
        for (int i = 15; i <= 18; ++i) {
            CHECK_THAT(letter_top(s.layer(i)), Catch::WithinAbs(letter_area, 0.1));
            CHECK_THAT(mm2(s.layer(i).resin_wells), Catch::WithinAbs(6. * 8., 0.1));
        }
        CHECK(has_fill(s.layer(18), erTopSolidInfill));
        CHECK(has_fill(s.layer(11), erTopSolidInfill));
    }
    SECTION("The letter tops")
    {
        Sliced s(wells_config(Mode::LowerHighest, generator), {raised_plaque()});
        s.process();
        // In the strokes, and the inside of the letter.
        CHECK(s.object().resin_wells().made == 2);
        for (int i = 16; i <= 18; ++i)
            CHECK(mm2(s.layer(i).resin_wells) > 6. * 8. + 40.);
        CHECK_THAT(mm2(s.layer(15).resin_wells), Catch::WithinAbs(6. * 8., 0.1));
        CHECK(s.layer(14).resin_wells.empty());
        CHECK_THAT(mm2(s.layer(14).lslices), Catch::WithinAbs(800., 0.1));
    }
    SECTION("All tops")
    {
        Sliced s(wells_config(Mode::LowerAll, generator), {raised_plaque()});
        s.process();
        CHECK(s.object().resin_wells().made == 3);
        CHECK(mm2(s.layer(14).resin_wells) > 570.);
        CHECK(mm2(s.layer(18).resin_wells) > 90.);
    }
    SECTION("Seal changes no outline")
    {
        auto config = wells_config(Mode::Seal, generator);
        config.set_deserialize_strict({{"wall_loops", 1}});
        Sliced s(config, {plate()}, [](Model &model) { model.objects.front()->add_volume(letter_o(14, 3, 2.2, 3.4), ModelVolumeType::NEGATIVE_VOLUME); });
        s.process();
        REQUIRE(s.object().layer_count() == 15);
        CHECK(s.object().resin_wells().made == 1);
        CHECK(wells_notice(s.object()).empty());
        for (int i = 11; i <= 14; ++i) {
            CHECK_THAT(mm2(s.layer(i).lslices), Catch::WithinAbs(800. - letter_area, 0.1));
            CHECK_THAT(mm2(s.layer(i).resin_wells), Catch::WithinAbs(letter_area, 0.1));
            // Two walls on the plate's outline and around the letter, two on the island inside it.
            CHECK(loops(*s.layer(i).get_region(0)) >= 6);
        }
        CHECK_THAT(mm2(s.layer(10).resin_well_floors), Catch::WithinAbs(letter_area, 0.1));
        CHECK(loops(*s.layer(10).get_region(0)) == 1);
    }
}

TEST_CASE("Resin wells: holes, slopes, thin strokes and thin plates are left out one by one", "[ResinWells]")
{
    const auto hole = [](double z0, double z1) {
        return [z0, z1](Model &model) { model.objects.front()->add_volume(box(4, 8, z0, 8, 12, z1), ModelVolumeType::NEGATIVE_VOLUME); };
    };
    SECTION("A hole through a lowered top keeps a wall")
    {
        const Mode mode = GENERATE(Mode::LowerBackdrop, Mode::Border);
        Sliced     s(wells_config(mode), {raised_plaque()}, hole(-1, 5));
        s.process();
        CHECK(s.object().resin_wells().left_out() == 0);
        const int    top  = mode == Mode::Border ? 18 : 14;
        const auto  &well = s.layer(top).resin_wells;
        REQUIRE_FALSE(well.empty());
        const LayerRegion &region = *s.layer(top).get_region(0);
        const float wall = float(ResinWells::wall_width(region.flow(frExternalPerimeter), region.flow(frPerimeter), 2));
        const ExPolygon ring_hole(Polygon{Point::new_scale(4, 8), Point::new_scale(8, 8), Point::new_scale(8, 12), Point::new_scale(4, 12)});
        // In the object's own frame the plate is centred.
        ExPolygons placed{ring_hole};
        const Point shift = -s.object().center_offset();
        for (ExPolygon &e : placed)
            e.translate(shift);
        CHECK(mm2(intersection_ex(offset_ex(placed, 0.98f * wall), well)) < 0.001);
        CHECK(mm2(intersection_ex(offset_ex(placed, 1.1f * wall), well)) > 0.5);
    }
    SECTION("A recess with a hole in its floor")
    {
        const auto drained = [](Model &model) {
            model.objects.front()->add_volume(box(5, 5, 2.2, 17, 15, 4), ModelVolumeType::NEGATIVE_VOLUME);
            model.objects.front()->add_volume(box(10, 9, -1, 12, 11, 4), ModelVolumeType::NEGATIVE_VOLUME);
        };
        Sliced s(wells_config(Mode::Seal), {plate()}, drained);
        CHECK_THROWS_WITH(s.process(), Catch::Contains("1 with a hole in the floor"));
        // A second recess that works: one line, no error.
        Sliced two(wells_config(Mode::Seal), {plate()}, [&drained](Model &model) {
            drained(model);
            model.objects.front()->add_volume(box(24, 5, 2.2, 36, 15, 4), ModelVolumeType::NEGATIVE_VOLUME);
        });
        two.process();
        // It is an ordinary counterbored hole then: no line about it.
        CHECK(two.object().resin_wells().made == 1);
        CHECK(two.object().resin_wells().drained == 1);
        CHECK(wells_notice(two.object()).empty());
    }
    SECTION("Strokes too thin for two walls and a pool")
    {
        TriangleMesh mesh = plate();
        double       x    = 3.;
        for (double w : {0.6, 1.5, 3.5, 4.}) {
            mesh.merge(box(x, 3, 3, x + w, 17, 4));
            x += w + 4.;
        }
        Sliced s(wells_config(Mode::LowerHighest), {mesh});
        s.process();
        CHECK(wells_notice(s.object()) == "Resin wells: 2 made, 2 left out (2 too narrow).");
    }
    SECTION("A slope")
    {
        indexed_triangle_set its = make_cube(40, 20, 9).its;
        for (Vec3f &v : its.vertices)
            if (v.z() > 1.f && v.x() < 1.f)
                v.z() = 6.f;
        TriangleMesh wedge(its);
        Sliced       alone(wells_config(Mode::LowerAll), {wedge});
        CHECK_THROWS_WITH(alone.process(), Catch::Contains("1 sloped top"));
        // Next to a level top on the same object it is counted, not refused.
        TriangleMesh both = wedge;
        both.merge(box(50, 0, 0, 70, 20, 5));
        Sliced s(wells_config(Mode::LowerAll), {both});
        s.process();
        CHECK(s.object().resin_wells().made == 1);
        CHECK(s.object().resin_wells().sloped == 1);
    }
    SECTION("A thin plate keeps three solid layers")
    {
        Sliced five(wells_config(Mode::LowerAll), {box(0, 0, 0, 30, 20, 1.)});
        five.process();
        CHECK(five.object().resin_wells().made == 1);
        CHECK(wells_notice(five.object()) == "Resin wells: 1 made. 1 less deep than set, to keep a solid floor.");
        CHECK(five.layer(2).resin_wells.empty());
        CHECK_FALSE(five.layer(3).resin_wells.empty());
        Sliced three(wells_config(Mode::LowerAll), {box(0, 0, 0, 30, 20, 0.6)});
        CHECK_THROWS_WITH(three.process(), Catch::Contains("1 too thin for a floor"));
    }
}

TEST_CASE("Resin wells: an error only when the whole plate has none", "[ResinWells]")
{
    const auto config = wells_config(Mode::Seal);
    {
        Sliced s(config, {make_cube(20, 20, 3)});
        try {
            s.process();
            FAIL("slicing succeeded");
        } catch (const SlicingError &e) {
            CHECK(e.objectId() == s.object().id().id);
            CHECK(std::string(e.what()).find("No resin well") != std::string::npos);
        }
        // The error says it all: no second line.
        CHECK(wells_notice(s.object()).empty());
    }
    Sliced s(config, {make_cube(20, 20, 3), plate()}, [](Model &model) {
        model.objects.back()->add_volume(box(5, 5, 2.2, 17, 15, 4), ModelVolumeType::NEGATIVE_VOLUME);
    });
    s.process();
    int made = 0, lines = 0;
    for (const PrintObject *object : s.print.objects()) {
        made += object->resin_wells().made;
        lines += wells_notice(*object).empty() ? 0 : 1;
    }
    CHECK(made == 1);
    CHECK(lines == 1);
}

TEST_CASE("Resin wells: the line about an object follows the other objects on the plate", "[ResinWells]")
{
    const auto config = wells_config(Mode::Seal);
    Sliced     s(config, {make_cube(20, 20, 3)});
    CHECK_THROWS_WITH(s.process(), Catch::Contains("No resin well"));
    CHECK(wells_notice(s.object()).empty());

    // A second object with a well: no error any more, and the first one, not sliced again, gets its line.
    Model        model(s.model);
    ModelObject *other = model.add_object();
    other->add_volume(plate());
    other->add_volume(box(5, 5, 2.2, 17, 15, 4), ModelVolumeType::NEGATIVE_VOLUME);
    other->add_instance()->set_offset(Vec3d(60, 0, 0));
    s.print.apply(model, config);
    REQUIRE(s.print.objects().size() == 2);
    s.process();
    for (const PrintObject *object : s.print.objects())
        CHECK(wells_notice(*object).empty() == (object->resin_wells().made > 0));

    // Without it the error is back.
    model.delete_object(size_t(1));
    s.print.apply(model, config);
    REQUIRE(s.print.objects().size() == 1);
    CHECK_THROWS_WITH(s.process(), Catch::Contains("No resin well"));
}

TEST_CASE("Resin wells: a border goes from the backdrop to the object's top", "[ResinWells]")
{
    const char *generator = GENERATE("classic", "arachne");
    CAPTURE(generator);
    auto config = wells_config(Mode::Border, generator);
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({{"nozzle_diameter", "0.4,0.4"}, {"filament_diameter", "1.75,1.75"}, {"enable_prime_tower", 0}});
    // The setting on the object, or on the base alone.
    const bool base_only = GENERATE(false, true);
    if (base_only)
        config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(Mode::Off));
    Sliced s(config, {plate()}, [base_only](Model &model) {
        ModelObject &object = *model.objects.front();
        ModelVolume *letter = object.add_volume(letter_o(14, 3, 3, 3.8));
        letter->config.set("extruder", 2);
        // Lower than the letter, like the badge's logo.
        ModelVolume *logo = object.add_volume(box(3, 5, 3, 11, 15, 3.4));
        logo->config.set("extruder", 2);
        object.volumes.front()->config.set("extruder", 1);
        if (base_only)
            object.volumes.front()->config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(Mode::Border));
    });
    s.process();
    REQUIRE(s.object().layer_count() == 19);
    CHECK(s.object().resin_wells().made == 2); // around the letter and inside it
    CHECK(wells_notice(s.object()).empty());
    check_no_overlap(s.object());

    int base = -1;
    for (size_t r = 0; r < s.object().num_printing_regions(); ++r)
        if (s.object().printing_region(r).config().wall_filament.value == 1 && !s.layer(0).get_region(int(r))->slices.empty())
            base = int(r);
    REQUIRE(base >= 0);
    const LayerRegion &region = *s.layer(18).get_region(base);
    const double wall = unscaled(ResinWells::wall_width(region.flow(frExternalPerimeter), region.flow(frPerimeter), 2));
    const double ring = 800. - (40. - 2. * wall) * (20. - 2. * wall);
    for (int i = 15; i <= 18; ++i) {
        CAPTURE(i);
        // The wall is the base's, keeps the base's outline and has two closed loops.
        CHECK_THAT(mm2(slices(s.layer(i), base)), Catch::WithinAbs(ring, 0.05));
        CHECK(loops(*s.layer(i).get_region(base)) == 2);
        const double art = 12. * 14. - 6. * 8. + (i <= 16 ? 80. : 0.);
        CHECK_THAT(mm2(s.layer(i).resin_wells), Catch::WithinAbs(800. - ring - art, 0.2));
    }
    // The object keeps its height and its backdrop.
    CHECK_THAT(mm2(s.layer(14).lslices), Catch::WithinAbs(800., 0.05));
    CHECK(has_fill(s.layer(14), erTopSolidInfill));
}

TEST_CASE("Resin wells: painted objects", "[ResinWells]")
{
    auto config = wells_config(Mode::Off);
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({{"nozzle_diameter", "0.4,0.4"},
                                   {"filament_diameter", "1.75,1.75"},
                                   {"filament_colour", "#FF0000;#00FF00"},
                                   {"single_extruder_multi_material", 1},
                                   {"enable_prime_tower", 0}});
    const Mode mode = GENERATE(Mode::LowerBackdrop, Mode::Border);
    config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(mode));
    // The top and one side of the plate are painted with filament 2.
    Sliced s(config, {raised_plaque()}, [](Model &model) {
        ModelVolume                &volume = *model.objects.front()->volumes.front();
        const indexed_triangle_set &its    = volume.mesh().its;
        TriangleSelector            selector(volume.mesh());
        for (int f = 0; f < int(its.indices.size()); ++f) {
            const Vec3f a = its.vertices[its.indices[f](0)], b = its.vertices[its.indices[f](1)], c = its.vertices[its.indices[f](2)];
            const Vec3f n = (b - a).cross(c - a).normalized();
            if (n.x() > 0.99f || (n.z() > 0.99f && std::abs(a.z() - 3.f) < 0.01f))
                selector.set_facet(f, EnforcerBlockerType::Extruder2);
        }
        volume.mmu_segmentation_facets.set(selector);
    });
    s.process();
    CHECK(s.object().resin_wells().made == 2);
    CHECK(s.object().resin_wells().left_out() == 0);
    check_no_overlap(s.object());
    if (mode == Mode::Border) {
        // The wall stands on the painted top but prints with the part's own filament. (The letter has painted sides itself.)
        Polygon letter{Point::new_scale(13.9, 2.9), Point::new_scale(26.1, 2.9), Point::new_scale(26.1, 17.1), Point::new_scale(13.9, 17.1)};
        letter.translate(-s.object().center_offset());
        for (int i = 15; i <= 18; ++i)
            for (size_t r = 0; r < s.object().num_printing_regions(); ++r)
                if (s.object().printing_region(r).config().wall_filament.value == 2) {
                    CAPTURE(i);
                    CHECK(mm2(opening_ex(diff_ex(slices(s.layer(i), int(r)), Polygons{letter}), scaled<float>(0.1))) < 0.01);
                }
    }
}

TEST_CASE("Resin wells: a part or modifier with its own setting", "[ResinWells]")
{
    const auto modifier = [](Mode mode) {
        return [mode](Model &model) {
            ModelVolume *volume = model.objects.front()->add_volume(box(-1, -1, -1, 13, 21, 6), ModelVolumeType::PARAMETER_MODIFIER);
            volume->config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(mode));
        };
    };
    SECTION("Wells only inside the modifier")
    {
        Sliced s(wells_config(Mode::Off), {raised_plaque()}, modifier(Mode::LowerBackdrop));
        s.process();
        CHECK(s.object().resin_wells().made >= 1);
        const BoundingBox well = get_extents(s.layer(14).resin_wells);
        CHECK(unscaled(well.size().x()) < 13.);
        CHECK(unscaled(well.size().x()) > 11.);
        check_no_overlap(s.object());
    }
    SECTION("Kept out by the modifier")
    {
        const Mode mode = GENERATE(Mode::LowerBackdrop, Mode::Border);
        Sliced     s(wells_config(mode), {raised_plaque()}, modifier(Mode::Off));
        s.process();
        CHECK(s.object().resin_wells().made >= 1);
        CHECK(s.object().resin_wells().not_closed == 0);
        const BoundingBox well  = get_extents(s.layer(mode == Mode::Border ? 18 : 14).resin_wells);
        const coord_t     edge  = scaled(13.) - s.object().center_offset().x();
        CHECK(well.min.x() > edge - scaled(0.05));
        check_no_overlap(s.object());
    }
    SECTION("The highest top of the part, not of the object")
    {
        auto config = wells_config(Mode::Off);
        Sliced s(config, {plate()}, [](Model &model) {
            ModelObject &object = *model.objects.front();
            object.add_volume(letter_o(14, 3, 3, 3.8));
            object.volumes.front()->config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(Mode::LowerHighest));
        });
        s.process();
        CHECK(mm2(s.layer(14).resin_wells) > 500.);
        CHECK_THAT(mm2(s.layer(18).lslices), Catch::WithinAbs(12. * 14. - 6. * 8., 0.1));
    }
}

TEST_CASE("Resin wells: floors are solid whatever the shell settings say", "[ResinWells]")
{
    auto config = wells_config(Mode::LowerHighest, GENERATE("classic", "arachne"));
    SECTION("No top shell") { config.set_deserialize_strict({{"top_shell_layers", 0}}); }
    SECTION("Open top surface") { config.set_deserialize_strict({{"top_surface_density", "0%"}}); }
    SECTION("Infill in place of the shells")
    {
        config.set_deserialize_strict({{"sparse_infill_pattern", "lockedzag"}, {"infill_instead_top_bottom_surfaces", 1}});
    }
    SECTION("A shell by thickness") { config.set_deserialize_strict({{"top_shell_layers", 1}, {"top_shell_thickness", 1.0}}); }
    Sliced s(config, {make_cube(30, 30, 6)});
    s.process();
    const ExPolygons floor = offset_ex(s.layer(26).resin_well_floors, scaled<float>(-0.6));
    REQUIRE_FALSE(floor.empty());
    CHECK(has_fill(s.layer(26), erTopSolidInfill));
    CHECK(covered_by(s.layer(26), floor, stTop) > 0.98 * mm2(floor));
    for (int i = 24; i <= 25; ++i) {
        CAPTURE(i);
        CHECK(covered_by(s.layer(i), floor, stInternal) < 0.01);
        CHECK_FALSE(has_fill(s.layer(i), erInternalInfill));
    }
}

TEST_CASE("Resin wells: what gives way", "[ResinWells]")
{
    SECTION("Spiral vase wins")
    {
        auto config = wells_config(Mode::LowerHighest);
        config.set_deserialize_strict({{"spiral_mode", 1}, {"wall_loops", 1}, {"top_shell_layers", 0}, {"sparse_infill_density", "0%"}});
        Sliced s(config, {make_cube(20, 20, 6)});
        REQUIRE_NOTHROW(s.process());
        CHECK(s.object().resin_wells().made == 0);
        CHECK(wells_notice(s.object()).find("spiral vase") != std::string::npos);
    }
    SECTION("Z contouring, curved tops and offset layers are off")
    {
        auto config = wells_config(Mode::LowerHighest);
        config.set_deserialize_strict({{"zaa_enabled", 1}, {"offset_layers", 1}, {"curved_tops_enabled", 1}});
        Sliced s(config, {make_cube(20, 20, 6)});
        s.process();
        CHECK_FALSE(s.object().need_z_contouring());
        CHECK(wells_notice(s.object()) == "Resin wells: 1 made. Off for this object: Z contouring, Curved tops, Offset layers.");
        for (const Layer *layer : s.object().layers()) {
            const ExtrusionEntityCollection flat = layer->get_region(0)->perimeters.flatten();
            for (const ExtrusionEntity *e : flat.entities)
                if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(e))
                    for (const ExtrusionPath &path : loop->paths) {
                        CHECK(path.z_offset == 0.);
                        CHECK_FALSE(path.z_contoured());
                    }
        }
    }
}

TEST_CASE("Resin wells: exported walls along a well have no seam gap", "[ResinWells]")
{
    auto config = wells_config(Mode::LowerHighest, GENERATE("classic", "arachne"));
    config.set_deserialize_strict({{"seam_gap", "1"}, {"use_relative_e_distances", true}, {"machine_start_gcode", ""}, {"machine_end_gcode", ""}});
    Sliced      s(config, {make_cube(30, 30, 6)});
    GCodeReader reader;
    reader.apply_config(config);
    struct Run { double z; Vec2d a, b; };
    std::vector<Run> runs;
    bool             printing = false, wall = false;
    reader.parse_buffer(Test::gcode(s.print), [&](GCodeReader &parser, const GCodeReader::GCodeLine &line) {
        if (line.raw().find(";TYPE:") == 0)
            wall = line.raw().find("wall") != std::string::npos;
        if (line.dist_XY(parser) < EPSILON)
            return;
        if (!wall || !line.extruding(parser)) {
            printing = false;
            return;
        }
        if (!printing)
            runs.push_back({line.new_Z(parser), Vec2d(parser.x(), parser.y()), Vec2d::Zero()});
        runs.back().b = Vec2d(line.new_X(parser), line.new_Y(parser));
        printing      = true;
    });
    int closed = 0, open = 0;
    for (const Run &run : runs) {
        CAPTURE(run.z);
        const double gap = (run.b - run.a).norm();
        if (run.z > 5.5) {
            CHECK(gap < 0.002);
            ++closed;
        } else if (run.z > 1. && run.z < 5.) {
            CHECK(gap > 0.5);
            ++open;
        }
    }
    CHECK(closed == 6);
    CHECK(open > 20);
}

TEST_CASE("Resin wells: slicing again after a change", "[ResinWells]")
{
    Sliced s(wells_config(Mode::Off), {make_cube(30, 30, 6)});
    s.process();
    CHECK_FALSE(s.object().resin_wells().enabled);
    // The other two settings do nothing without a mode.
    s.config.set_deserialize_strict({{"wall_loops", 3}});
    s.print.apply(s.model, s.config);
    CHECK(s.object().is_step_done(posSlice));
    CHECK_FALSE(s.object().is_step_done(posPerimeters));

    s.config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(Mode::LowerAll));
    s.print.apply(s.model, s.config);
    CHECK_FALSE(s.object().is_step_done(posSlice));
    s.process();
    const double three = mm2(s.layer(29).resin_wells);
    CHECK(three > 700.);

    // The pocket is as wide as the walls around it.
    s.config.set_deserialize_strict({{"wall_loops", 2}});
    s.print.apply(s.model, s.config);
    CHECK_FALSE(s.object().is_step_done(posSlice));
    s.process();
    CHECK(mm2(s.layer(29).resin_wells) > three + 10.);

    s.config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(Mode::Off));
    s.print.apply(s.model, s.config);
    s.process();
    CHECK(s.layer(29).resin_wells.empty());
    CHECK_THAT(mm2(s.layer(29).lslices), Catch::WithinAbs(900., 0.05));
    CHECK(wells_notice(s.object()).empty());
}

TEST_CASE("Resin wells: the settings of an older project", "[ResinWells]")
{
    DynamicPrintConfig config;
    CHECK_FALSE(keep_legacy_resin_rim(config));
    CHECK_FALSE(config.has("resin_well_mode"));
    config.set_key_value("resin_rim_layers", new ConfigOptionInt(4));
    CHECK(keep_legacy_resin_rim(config));
    CHECK(config.opt_enum<Mode>("resin_well_mode") == Mode::LowerHighest);
    CHECK(config.opt_int("resin_rim_layers") == 4);
    // A mode that is there stays, unless the file is read on top of a filled-in config.
    config.set_key_value("resin_rim_layers", new ConfigOptionInt(0));
    CHECK_FALSE(keep_legacy_resin_rim(config));
    CHECK(keep_legacy_resin_rim(config, true));
    CHECK(config.opt_enum<Mode>("resin_well_mode") == Mode::Off);
}

TEST_CASE("Resin wells: settings on the object and a part survive a project file", "[ResinWells]")
{
    const auto  config = wells_config(Mode::LowerBackdrop);
    Model       model;
    ModelObject *object = model.add_object();
    object->name        = "plaque";
    object->add_volume(plate());
    object->add_volume(letter_o(14, 3, 3, 3.8));
    object->add_instance();
    object->config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(Mode::Border));
    object->volumes.back()->config.set_key_value("resin_well_mode", new ConfigOptionEnum<Mode>(Mode::Seal));
    object->volumes.back()->config.set_key_value("resin_rim_layers", new ConfigOptionInt(5));

    const std::string path = Test::scratch_path(".3mf").string();
    {
        DynamicPrintConfig out = config;
        StoreParams        params;
        params.path     = path.c_str();
        params.model    = &model;
        params.config   = &out;
        params.strategy = SaveStrategy::Zip64;
        REQUIRE(store_bbs_3mf(params));
    }
    Model                     loaded;
    DynamicPrintConfig        in;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Enable);
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    REQUIRE(load_bbs_3mf(path.c_str(), &in, &substitutions, &loaded, &plates, &presets, &is_bbl, &version, nullptr,
                         LoadStrategy::LoadModel | LoadStrategy::LoadConfig));
    release_PlateData_list(plates);
    CHECK(in.opt_enum<Mode>("resin_well_mode") == Mode::LowerBackdrop);
    REQUIRE(loaded.objects.size() == 1);
    REQUIRE(loaded.objects.front()->volumes.size() == 2);
    const auto mode_of = [](const ModelConfig &c) { return Mode(c.option("resin_well_mode")->getInt()); };
    CHECK(mode_of(loaded.objects.front()->config) == Mode::Border);
    CHECK_FALSE(loaded.objects.front()->volumes.front()->config.has("resin_well_mode"));
    CHECK(mode_of(loaded.objects.front()->volumes.back()->config) == Mode::Seal);
    CHECK(loaded.objects.front()->volumes.back()->config.option("resin_rim_layers")->getInt() == 5);
}

TEST_CASE("Resin wells: a flat top right on a slicing plane", "[ResinWells]")
{
    const auto on_plane = [](double layer_height, int k) { return 0.2 + (k + 0.5) * layer_height; };
    // The last layer that has the whole plate.
    const auto plate_top = [](const PrintObject &object) {
        int top = -1;
        for (int i = 0; i < int(object.layer_count()); ++i)
            if (get_extents(object.get_layer(i)->lslices).size().x() > scaled(39.9))
                top = i;
        return top;
    };
    SECTION("The top of the object")
    {
        const std::pair<double, double> c = GENERATE(std::make_pair(0.2, 2.5), std::make_pair(0.2, 0.9), std::make_pair(0.2, 3.5), std::make_pair(0.16, 3.0),
                                                     std::make_pair(0.08, 2.0), std::make_pair(0.08, 4.0));
        const Mode mode = GENERATE(Mode::LowerHighest, Mode::LowerAll);
        CAPTURE(c.first, c.second);
        auto config = wells_config(mode);
        config.set_deserialize_strict({{"layer_height", c.first}});
        Sliced s(config, {box(0, 0, 0, 40, 20, c.second)});
        REQUIRE_NOTHROW(s.process());
        CHECK(s.object().resin_wells().made == 1);
        CHECK(s.object().resin_wells().sloped == 0);
        CHECK(mm2(s.object().layers().back()->resin_wells) > 600.);
    }
    SECTION("The letters are lowered, not the backdrop")
    {
        TriangleMesh mesh = plate();
        mesh.merge(letter_o(14, 3, 3, 3.5));
        Sliced s(wells_config(Mode::LowerHighest), {mesh});
        s.process();
        CHECK(s.object().resin_wells().left_out() == 0);
        const int top = plate_top(s.object());
        REQUIRE(top + 1 < int(s.object().layer_count()));
        CHECK_THAT(mm2(s.layer(top - 1).lslices), Catch::WithinAbs(800., 100.));
        CHECK(mm2(s.layer(top - 1).resin_wells) < 100.);
        CHECK(mm2(s.object().layers().back()->resin_wells) > 6. * 8. + 40.);
    }
    SECTION("A backdrop, over many heights")
    {
        const double layer_height = GENERATE(0.2, 0.16, 0.08);
        const int    first        = layer_height < 0.1 ? 20 : 8;
        std::vector<double> heights;
        for (int k = first; k < first + 14; ++k)
            heights.push_back(on_plane(layer_height, k));
        // Next to a plane, and no multiple of anything.
        for (double off : {-0.001, -0.00001, 0.00001, 0.001})
            heights.push_back(on_plane(layer_height, first + 3) + off);
        for (double h : {2.33, 2.41, 3.07})
            heights.push_back(h);
        auto config = wells_config(Mode::LowerBackdrop);
        config.set_deserialize_strict({{"layer_height", layer_height}, {"sparse_infill_density", "0%"}});
        for (double h : heights) {
            CAPTURE(layer_height, h);
            TriangleMesh mesh = box(0, 0, 0, 40, 20, h);
            mesh.merge(letter_o(14, 3, h, h + 1.));
            Sliced s(config, {mesh});
            REQUIRE_NOTHROW(s.process());
            CHECK(s.object().resin_wells().made == 2);
            CHECK(s.object().resin_wells().left_out() == 0);
            const int top = plate_top(s.object());
            REQUIRE(top > 3);
            // Three layers deep, down from the plate's own last layer.
            CHECK(mm2(s.layer(top).resin_wells) > 540.);
            CHECK(mm2(s.layer(top - 2).resin_wells) > 540.);
            CHECK(s.layer(top - 3).resin_wells.empty());
        }
    }
    SECTION("On a turned model")
    {
        // The corners of the top end up a rounding error apart.
        TriangleMesh mesh = box(0, 0, 0, 40, 20, 2.5);
        mesh.merge(letter_o(14, 3, 2.5, 3.5));
        mesh.rotate_x(0.7f);
        mesh.rotate_y(0.4f);
        Sliced s(wells_config(Mode::LowerBackdrop), {mesh}, [](Model &model) {
            ModelObject &object = *model.objects.front();
            const Transform3d back(Eigen::AngleAxisd(-double(0.7f), Vec3d::UnitX()) * Eigen::AngleAxisd(-double(0.4f), Vec3d::UnitY()));
            object.volumes.front()->set_transformation(Geometry::Transformation(back * object.volumes.front()->get_matrix()));
            object.invalidate_bounding_box();
            object.ensure_on_bed();
        });
        s.process();
        CHECK(s.object().resin_wells().sloped == 0);
        CHECK(s.object().resin_wells().made >= 1);
    }
}

TEST_CASE("Resin wells: regions share walls only with the same number of them", "[ResinWells]")
{
    PrintRegionConfig off = PrintRegionConfig::defaults();
    off.wall_loops.value  = 3;
    const auto with       = [&off](Mode mode, int own) {
        PrintRegionConfig config           = off;
        config.resin_well_mode.value       = mode;
        config.resin_rim_wall_loops.value  = own;
        return PrintRegion(config);
    };
    const PrintRegion plain(off);
    // Off: what is stored for the wells means nothing.
    CHECK(Layer::is_perimeter_compatible(plain, with(Mode::Off, 5)));
    // A mode alone changes no wall, so a modifier does not cut the object in two.
    CHECK(Layer::is_perimeter_compatible(plain, with(Mode::Border, 0)));
    CHECK_FALSE(Layer::is_perimeter_compatible(plain, with(Mode::Border, 5)));
    CHECK_FALSE(Layer::is_perimeter_compatible(with(Mode::Seal, 2), with(Mode::Seal, 5)));
    CHECK(Layer::is_perimeter_compatible(with(Mode::Seal, 5), with(Mode::LowerAll, 5)));
}

TEST_CASE("Resin wells: a floor near the bed is solid too", "[ResinWells]")
{
    const auto fill_volume = [](const Layer &layer) {
        double volume = 0.;
        for (const LayerRegion *region : layer.regions())
            volume += region->fills.total_volume();
        return volume;
    };
    // The floor of this recess is the first layer, or the first three.
    const double from   = GENERATE(0.2, 0.6);
    const auto   recess = [from](Model &model) { model.objects.front()->add_volume(box(5, 5, from, 35, 15, 4), ModelVolumeType::NEGATIVE_VOLUME); };
    const auto   volume = [&](Mode mode, const char *key, const char *value, int layer) {
        auto config = wells_config(mode);
        config.set_deserialize_strict({{"elefant_foot_compensation_layers", 2}});
        config.set_deserialize_strict({{key, value}});
        Sliced s(config, {plate()}, recess);
        s.process();
        return fill_volume(s.layer(layer));
    };
    CAPTURE(from);
    CHECK_THAT(volume(Mode::Seal, "bottom_surface_density", "40%", 0), Catch::WithinRel(volume(Mode::Seal, "bottom_surface_density", "100%", 0), 0.01));
    CHECK(volume(Mode::Off, "bottom_surface_density", "40%", 0) < 0.8 * volume(Mode::Off, "bottom_surface_density", "100%", 0));
    if (from > 0.5)
        CHECK_THAT(volume(Mode::Seal, "elefant_foot_layers_density", "50%", 1), Catch::WithinRel(volume(Mode::Seal, "elefant_foot_layers_density", "100%", 1), 0.01));
}

TEST_CASE("Resin wells: with a raft, elephant foot compensation or variable layers", "[ResinWells]")
{
    const char *generator = GENERATE("classic", "arachne");
    CAPTURE(generator);
    // The top three layers of a plate are a pocket with two closed walls on a solid floor.
    const auto check_plate = [](const PrintObject &object) {
        CHECK(object.resin_wells().made == 1);
        CHECK(object.resin_wells().left_out() == 0);
        const int count = int(object.layer_count());
        for (int i = count - 3; i < count; ++i) {
            CAPTURE(i);
            const Layer &layer = *object.get_layer(i);
            CHECK(mm2(layer.resin_wells) > 650.);
            CHECK(mm2(intersection_ex(layer.lslices, layer.resin_wells)) < 0.01);
            CHECK(loops(*layer.get_region(0)) == 2);
        }
        CHECK(object.get_layer(count - 4)->resin_wells.empty());
        CHECK(has_fill(*object.get_layer(count - 4), erTopSolidInfill));
    };
    SECTION("Raft")
    {
        auto config = wells_config(Mode::LowerHighest, generator);
        config.set_deserialize_strict({{"raft_layers", 2}});
        Sliced s(config, {box(0, 0, 0, 40, 20, 2.)});
        s.process();
        CHECK(s.layer(0).id() > 0);
        check_plate(s.object());
    }
    SECTION("Elephant foot, also on the layers of the pocket")
    {
        auto config = wells_config(Mode::LowerHighest, generator);
        config.set_deserialize_strict({{"elefant_foot_compensation", 0.2}, {"elefant_foot_compensation_layers", GENERATE(1, 6)}});
        Sliced s(config, {box(0, 0, 0, 40, 20, 1.2)});
        s.process();
        check_plate(s.object());
    }
    SECTION("Variable layer height")
    {
        Sliced s(wells_config(Mode::LowerBackdrop, generator), {raised_plaque()},
                 [](Model &model) { model.objects.front()->layer_height_profile.set({0., 0.2, 1.6, 0.2, 2.4, 0.1, 3.8, 0.1}); });
        s.process();
        const PrintObject &object = s.object();
        CHECK(object.resin_wells().made == 2);
        CHECK(object.resin_wells().left_out() == 0);
        REQUIRE(object.layer_count() > 22);
        int deep = 0;
        for (const Layer *layer : object.layers())
            if (mm2(layer->resin_wells) > 500.) {
                ++deep;
                CHECK(layer->height < 0.15);
            }
        CHECK(deep == 3);
    }
}

TEST_CASE("Resin wells: new walls on the same slices", "[ResinWells]")
{
    // Two parts with their own filaments, a border and its two wells.
    auto config = wells_config(Mode::Border, GENERATE("classic", "arachne"));
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({{"nozzle_diameter", "0.4,0.4"}, {"filament_diameter", "1.75,1.75"}, {"enable_prime_tower", 0}});
    Sliced s(config, {plate()}, [](Model &model) {
        model.objects.front()->add_volume(letter_o(14, 3, 3, 3.8))->config.set("extruder", 2);
        model.objects.front()->volumes.front()->config.set("extruder", 1);
    });
    s.process();
    struct Region
    {
        size_t loops;
        double slices, walls, fills, wells;
    };
    const auto state = [&s]() {
        std::vector<Region> out;
        for (const Layer *layer : s.object().layers())
            for (size_t r = 0; r < layer->region_count(); ++r) {
                const LayerRegion &region = *layer->get_region(int(r));
                out.push_back({loops(region), mm2(slices(*layer, int(r))), region.perimeters.total_volume(), region.fills.total_volume(), mm2(layer->resin_wells)});
            }
        return out;
    };
    const std::vector<Region> before  = state();
    const std::string         overlap = s.config.opt_serialize("infill_wall_overlap");
    REQUIRE(overlap != "35%");
    for (const std::string &value : {std::string("35%"), overlap}) {
        s.config.set_deserialize_strict({{"infill_wall_overlap", value}});
        s.print.apply(s.model, s.config);
        CHECK(s.object().is_step_done(posSlice));
        CHECK_FALSE(s.object().is_step_done(posPerimeters));
        s.process();
        CHECK(s.object().resin_wells().made == 2);
        const std::vector<Region> after = state();
        REQUIRE(after.size() == before.size());
        for (size_t i = 0; i < after.size(); ++i) {
            CAPTURE(value, i);
            CHECK(after[i].loops == before[i].loops);
            CHECK_THAT(after[i].slices, Catch::WithinAbs(before[i].slices, 0.01));
            CHECK_THAT(after[i].walls, Catch::WithinAbs(before[i].walls, 0.02 + 0.01 * before[i].walls));
            if (value == overlap)
                CHECK_THAT(after[i].fills, Catch::WithinAbs(before[i].fills, 0.02 + 0.01 * before[i].fills));
            CHECK_THAT(after[i].wells, Catch::WithinAbs(before[i].wells, 0.01));
        }
    }
}

TEST_CASE("Resin wells: walls at the resin in a thin rim", "[ResinWells]")
{
    // Arachne prints a rim narrower than two lines as one line. Where the rest of it is wider, the line at the resin is not a
    // loop then: it ends on that one line. The object's line names such a well.
    const double left = GENERATE(0.5, 0.7, 0.9, 1.1, 1.3), right = GENERATE(0.9, 1.6);
    CAPTURE(left, right);
    Sliced s(wells_config(Mode::Seal), {box(0, 0, 0, 24, 16, 2)}, [left, right](Model &model) {
        model.objects.front()->add_volume(box(left, left, 1, 24 - right, 16 - right, 4), ModelVolumeType::NEGATIVE_VOLUME);
    });
    s.process();
    CHECK(s.object().resin_wells().made == 1);
    const bool thin = left < 0.8;
    CHECK(s.object().resin_wells().thin_walls == (thin ? 1 : 0));
    for (int i = 5; i < int(s.object().layer_count()); ++i) {
        CAPTURE(i);
        const ExPolygons &wells = s.layer(i).resin_wells;
        REQUIRE(wells.size() == 1);
        const Polygons                  rim    = offset(wells, scaled<float>(0.6));
        const Point                     centre = get_extents(wells).center();
        const ExtrusionEntityCollection flat   = s.layer(i).get_region(0)->perimeters.flatten();
        int                             closed = 0;
        for (const ExtrusionEntity *entity : flat.entities)
            if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(entity))
                closed += loop->polygon().contains(centre) && diff_pl(entity->as_polylines(), rim).empty();
        if (!thin)
            CHECK(closed >= 1);
        else if (closed == 0)
            for (const ExtrusionEntity *entity : flat.entities) {
                if (entity->is_loop())
                    continue;
                for (const Point &end : {entity->first_point(), entity->last_point()}) {
                    double gap = std::numeric_limits<double>::max();
                    for (const ExtrusionEntity *other : flat.entities)
                        if (other != entity)
                            for (const Polyline &polyline : other->as_polylines())
                                for (const Line &line : polyline.lines())
                                    gap = std::min(gap, unscale<double>(line.distance_to(end)));
                    CHECK(gap < 0.1);
                }
            }
    }
}
