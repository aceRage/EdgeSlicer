// EdgeSlicer: an organic tree with support groups must print every roof layer once.
//
// generate_interface_layers() returned a precomputed organic roof layer it had reused twice: once as
// its own output, once from the input list it merges with. Without support groups only the first layer
// at a height is printed, so nothing showed. With two or more groups, generate_support_toolpaths()
// takes every further layer at that height for another group's and prints it as well, so the roof was
// filled twice at the same Z. It happens at the heights where some tree body passes the roof, which
// is why the fixture has a third deck above the two whose roofs are measured.

#include <catch2/catch.hpp>

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Support/SupportCommon.hpp"
#include "libslic3r/Support/SupportLayer.hpp"
#include "libslic3r/Support/SupportParameters.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;

namespace {

// The underside of decks A and B.
constexpr double DECK_Z = 8.;

ModelVolume* add_box(ModelObject &object, double x0, double y0, double z0, double dx, double dy, double dz)
{
    TriangleMesh box = make_cube(dx, dy, dz);
    // Around the middle of the default 200 x 200 mm bed: organic support is cut at the bed's edge.
    box.translate(float(x0 + 100.), float(y0 + 100.), float(z0));
    return object.add_volume(box);
}

// A pillar with deck A on its left and deck B on its right at the same height, and deck C higher up
// behind them. The trees under C pass the heights of A's and B's roofs. volumes[1] is A, [2] is B.
void slice(Print &print, Model &model, const std::function<void(DynamicPrintConfig &)> &configure,
           const std::function<void(ModelVolume &a, ModelVolume &b)> &tweak, bool base_slab = false)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "enable_support",                  "1" },
        { "support_type",                    "tree(auto)" },
        { "support_style",                   "organic" },
        { "support_interface_top_layers",    "3" },
        { "support_interface_bottom_layers", "0" },
        { "support_interface_spacing",       "0.5" },
        { "support_top_z_distance",          "0.2" },
        { "layer_height",                    "0.2" },
        { "initial_layer_print_height",      "0.2" },
        { "nozzle_diameter",                 "0.4,0.4" },
        { "filament_diameter",               "1.75,1.75" },
        { "filament_type",                   "PLA;PLA" },
        { "filament_soluble",                "0,0" },
        { "enable_prime_tower",              "0" },
    });
    if (configure)
        configure(config);

    ModelObject *object = model.add_object();
    object->name = "three_decks";
    add_box(*object, -5., -8., 0., 10., 16., DECK_Z);
    ModelVolume *a = add_box(*object, -25., -10., DECK_Z, 30., 20., 2.);
    ModelVolume *b = add_box(*object, 5., -10., DECK_Z, 20., 20., 2.);
    add_box(*object, -5., -8., DECK_Z, 10., 16., 6.);
    add_box(*object, -10., 5., DECK_Z + 6., 20., 25., 2.);
    if (base_slab)
        add_box(*object, -30., -12., 0., 60., 44., 1.);
    if (tweak)
        tweak(*a, *b);
    object->add_instance();
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.set_status_silent();
    print.process();
}

void put_in_group(ModelVolume &volume, const char *name) { volume.config.set_key_value("support_group", new ConfigOptionString(name)); }

void collect_paths(const ExtrusionEntity &ee, std::vector<const ExtrusionPath*> &out)
{
    if (const auto *coll = dynamic_cast<const ExtrusionEntityCollection*>(&ee)) {
        for (const ExtrusionEntity *e : coll->entities)
            collect_paths(*e, out);
    } else if (const auto *path = dynamic_cast<const ExtrusionPath*>(&ee))
        out.push_back(path);
    else if (const auto *mp = dynamic_cast<const ExtrusionMultiPath*>(&ee))
        for (const ExtrusionPath &p : mp->paths)
            out.push_back(&p);
    else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(&ee))
        for (const ExtrusionPath &p : loop->paths)
            out.push_back(&p);
}

struct Outcome {
    // Interface length by print_z left of the pillar (A) and right of it (B), up to the underside of the two decks.
    std::map<double, double> a, b;
    // The same for what a group sends to its own filament.
    double                   own_filament { 0. };
    // Length of support lines (any role) printed again over an identical line at the same height.
    double                   doubled { 0. };

    static double total(const std::map<double, double> &side) { double t = 0.; for (const auto &kv : side) t += kv.second; return t; }
};

Outcome measure(const Print &print)
{
    REQUIRE(! print.objects().empty());
    const PrintObject &object = *print.objects().front();
    REQUIRE(! object.support_layers().empty());
    // The pillar stands midway between A and B.
    const BoundingBox pillar = get_extents(object.layers()[object.layers().size() / 3]->lslices);
    const coord_t     split  = pillar.center().x();

    Outcome out;
    for (const SupportLayer *layer : object.support_layers()) {
        std::vector<const ExtrusionPath*> paths;
        collect_paths(layer->support_fills, paths);
        const size_t num_shared = paths.size();
        for (const auto &kv : layer->interface_by_extruder)
            collect_paths(kv.second, paths);
        std::set<std::tuple<int, Point, Point>> seen;
        for (size_t i = 0; i < paths.size(); ++ i) {
            const ExtrusionPath &path = *paths[i];
            const Points        &pts  = path.polyline.points;
            for (size_t k = 1; k < pts.size(); ++ k) {
                Point p = pts[k - 1], q = pts[k];
                const double len = unscale<double>((q - p).cast<double>().norm());
                if (q < p)
                    std::swap(p, q);
                if (len > 0.5 && ! seen.emplace(int(path.role()), p, q).second)
                    out.doubled += len;
                if (path.role() == erSupportMaterialInterface && layer->print_z < DECK_Z + EPSILON) {
                    (p.x() < split ? out.a : out.b)[layer->print_z] += len;
                    if (i >= num_shared)
                        out.own_filament += len;
                }
            }
        }
    }
    return out;
}

// The decks are flat, so every roof layer under one of them covers about the same area.
void check_even_layers(const std::map<double, double> &side, size_t num_layers)
{
    REQUIRE(side.size() == num_layers);
    double lo = std::numeric_limits<double>::max(), hi = 0.;
    for (const auto &kv : side) {
        INFO("z " << kv.first << ": " << kv.second << " mm");
        lo = std::min(lo, kv.second);
        hi = std::max(hi, kv.second);
    }
    CHECK(lo > 50.);
    CHECK(hi < 1.25 * lo);
}

} // namespace

TEST_CASE("Organic support groups: every roof layer is printed once", "[SupportMaterial][support_groups][tree][organic_group_interface]")
{
    Print   control_print;
    Model   control_model;
    slice(control_print, control_model, nullptr, nullptr);
    REQUIRE(control_print.objects().front()->support_groups().size() == 1);
    const Outcome control = measure(control_print);
    REQUIRE(control.doubled == 0.);
    check_even_layers(control.a, 3);
    check_even_layers(control.b, 3);

    Print print;
    Model model;

    SECTION("only one group has a roof") {
        slice(print, model, nullptr, [](ModelVolume &, ModelVolume &b) {
            put_in_group(b, "B");
            b.config.set_key_value("support_interface_top_layers", new ConfigOptionInt(0));
        });
        REQUIRE(print.objects().front()->support_groups().size() == 2);
        const Outcome out = measure(print);
        CHECK(out.doubled == 0.);
        check_even_layers(out.a, 3);
        CHECK(Outcome::total(out.a) == Approx(Outcome::total(control.a)).epsilon(0.05));
    }
    SECTION("both groups have a roof at the same heights") {
        slice(print, model, nullptr, [](ModelVolume &, ModelVolume &b) {
            put_in_group(b, "B");
            b.config.set_key_value("support_interface_spacing", new ConfigOptionFloat(0.));
        });
        REQUIRE(print.objects().front()->support_groups().size() == 2);
        const Outcome out = measure(print);
        CHECK(out.doubled == 0.);
        // Both groups' own layers are still there, at the same three heights, B's denser than A's.
        check_even_layers(out.a, 3);
        check_even_layers(out.b, 3);
        CHECK(Outcome::total(out.a) == Approx(Outcome::total(control.a)).epsilon(0.05));
        CHECK(Outcome::total(out.b) > 1.3 * Outcome::total(control.b));
        CHECK(Outcome::total(out.b) < 2.3 * Outcome::total(control.b));
    }
    SECTION("three groups") {
        slice(print, model, nullptr, [](ModelVolume &a, ModelVolume &b) {
            put_in_group(a, "A");
            a.config.set_key_value("support_interface_spacing", new ConfigOptionFloat(0.3));
            put_in_group(b, "B");
            b.config.set_key_value("support_interface_top_layers", new ConfigOptionInt(5));
        });
        REQUIRE(print.objects().front()->support_groups().size() == 3);
        const Outcome out = measure(print);
        CHECK(out.doubled == 0.);
        check_even_layers(out.a, 3);
        check_even_layers(out.b, 5);
    }
    SECTION("a group with its own interface filament") {
        slice(print, model, nullptr, [](ModelVolume &, ModelVolume &b) {
            put_in_group(b, "B");
            b.config.set_key_value("support_interface_filament", new ConfigOptionInt(2));
        });
        REQUIRE(print.objects().front()->support_groups().size() == 2);
        const Outcome out = measure(print);
        CHECK(out.doubled == 0.);
        check_even_layers(out.a, 3);
        check_even_layers(out.b, 3);
        CHECK(out.own_filament == Approx(Outcome::total(control.b)).epsilon(0.05));
        CHECK(Outcome::total(out.a) == Approx(Outcome::total(control.a)).epsilon(0.05));
    }
    SECTION("a part that differs only in the interface loop pattern") {
        slice(print, model, nullptr, [](ModelVolume &, ModelVolume &b) {
            b.config.set_key_value("support_interface_loop_pattern", new ConfigOptionBool(true));
        });
        REQUIRE(print.objects().front()->support_groups().size() == 2);
        const Outcome out = measure(print);
        CHECK(out.doubled == 0.);
        CHECK(Outcome::total(out.a) == Approx(Outcome::total(control.a)).epsilon(0.05));
        CHECK(Outcome::total(out.b) == Approx(Outcome::total(control.b)).epsilon(0.05));
    }
}

TEST_CASE("Organic support groups: bottom interfaces and the woven interface are printed once",
          "[SupportMaterial][support_groups][tree][organic_group_interface]")
{
    Print print;
    Model model;

    SECTION("support standing on the model, with bottom interface layers") {
        slice(print, model,
              [](DynamicPrintConfig &config) { config.set_deserialize_strict({ { "support_interface_bottom_layers", "2" } }); },
              [](ModelVolume &, ModelVolume &b) {
                  put_in_group(b, "B");
                  b.config.set_key_value("support_interface_bottom_layers", new ConfigOptionInt(3));
              }, true);
        REQUIRE(print.objects().front()->support_groups().size() == 2);
        const Outcome out = measure(print);
        CHECK(out.doubled == 0.);
        // Roof layers near the decks, bottom layers near the slab, on both sides.
        for (const std::map<double, double> *side : { &out.a, &out.b }) {
            REQUIRE(! side->empty());
            CHECK(side->rbegin()->first > DECK_Z - 0.5);
            CHECK(side->begin()->first < 2.);
        }
    }
    SECTION("the woven interface") {
        slice(print, model,
              [](DynamicPrintConfig &config) {
                  config.set_deserialize_strict({ { "support_filament", "1" }, { "support_interface_filament", "2" }, { "support_interface_interlock", "1" } });
              },
              [](ModelVolume &, ModelVolume &b) {
                  put_in_group(b, "B");
                  b.config.set_key_value("support_interface_spacing", new ConfigOptionFloat(0.));
              });
        const PrintObject &object = *print.objects().front();
        REQUIRE(object.support_groups().size() == 2);
        CHECK(std::any_of(object.support_layers().begin(), object.support_layers().end(), [](const SupportLayer *l) { return l->interlock_woven; }));
        CHECK(measure(print).doubled == 0.);
    }
}

// No setting makes a base interface layer any more, so the base half of the merge is checked here, on
// the function itself.
TEST_CASE("generate_interface_layers lists a reused organic roof layer once", "[SupportMaterial][tree][organic_group_interface]")
{
    Print print;
    Model model;
    slice(print, model, nullptr, nullptr);
    const PrintObject &object = *print.objects().front();

    SupportParameters params(object);
    REQUIRE(params.support_style == smsTreeOrganic);
    params.num_top_interface_layers      = 3;
    params.num_top_base_interface_layers = 1;
    params.has_top_contacts              = true;

    SupportGeneratorLayerStorage storage;
    auto square = [](double x, double size) {
        Polygon poly { { 0, 0 }, { coord_t(scale_(size)), 0 }, { coord_t(scale_(size)), coord_t(scale_(size)) }, { 0, coord_t(scale_(size)) } };
        poly.translate(coord_t(scale_(x)), 0);
        return Polygons{ poly };
    };
    auto layer = [&](SupporLayerType type, double z, Polygons polygons) {
        SupportGeneratorLayer &l = storage.allocate(type);
        l.print_z  = z;
        l.bottom_z = z - 0.2;
        l.height   = 0.2;
        l.polygons = std::move(polygons);
        return &l;
    };
    // Tree body up to z = 0.8 only, so the roof at 1.0 is merged but never reused.
    SupportGeneratorLayersPtr intermediate, roof, base_roof;
    for (double z : { 0.2, 0.4, 0.6, 0.8 })
        intermediate.push_back(layer(SupporLayerType::Base, z, square(0., 5.)));
    base_roof.push_back(layer(SupporLayerType::Base, 0.6, square(20., 10.)));
    for (double z : { 0.8, 1.0 })
        roof.push_back(layer(SupporLayerType::TopInterface, z, square(20., 10.)));
    const SupportGeneratorLayersPtr roof_in = roof, base_roof_in = base_roof;

    auto [interface_layers, base_interface_layers] = generate_interface_layers(object.config(), params, {}, {}, roof, base_roof, intermediate, storage);

    CHECK(interface_layers == roof_in);
    CHECK(base_interface_layers == base_roof_in);
    for (const SupportGeneratorLayersPtr *layers : { &interface_layers, &base_interface_layers })
        for (const SupportGeneratorLayer *l : *layers)
            CHECK(area(l->polygons) == Approx(100. / (SCALING_FACTOR * SCALING_FACTOR)).epsilon(0.001));
}
