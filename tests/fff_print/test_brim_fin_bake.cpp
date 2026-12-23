// Brim fins baked into the model (libslic3r/Support/FinBake.hpp, tests/design_brim_upgrades.md 2.9 and 6.1, BF-3
// cases 19-23): the bake builds the sections the live brim fins print (brim_fin_slices, the one geometry source) as a
// part of the object, its webs running into the part so they fuse and its body keeping its gap; the live setting goes
// off on the object itself, so a print-wide brim_fins cannot add the fins again; the part is saved in the 3MF and is
// in the object's exported mesh (STL); and everything the bake changes is one change of one object, which one undo
// snapshot takes back.

#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include <boost/filesystem.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Support/BrimFins.hpp"
#include "libslic3r/Support/FinBake.hpp"
#include "libslic3r/Support/FinMesh.hpp"
#include "libslic3r/Support/SupportLayer.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleMeshSlicer.hpp"
#include "libslic3r/Utils.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

using BbSettings = std::vector<std::pair<std::string, std::string>>;

double bb_area(const ExPolygons &expolys)
{
    double a = 0.;
    for (const ExPolygon &e : expolys)
        a += e.area();
    return unscaled(unscaled(a));
}

bool bb_inside(const ExPolygons &islands, const Point &p)
{
    return std::any_of(islands.begin(), islands.end(), [&p](const ExPolygon &e) { return e.contains(p); });
}

Point bb_point(const Vec2d &v) { return Point(scaled(v.x()), scaled(v.y())); }

DynamicPrintConfig bb_config(const BbSettings &extra = {})
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "enable_support", "0" },
        { "enable_prime_tower", "0" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "brim_fins", "auto" },
        { "elefant_foot_compensation", "0" },
    });
    for (const auto &kv : extra)
        config.set_deserialize_strict(kv.first, kv.second);
    return config;
}

struct BbPrint
{
    Model              model;
    Print              print;
    DynamicPrintConfig config;
    ModelObject       *src = nullptr;
    const PrintObject &po() const { return *print.objects().front(); }
};

void bb_process(Print &print, Model &model, const DynamicPrintConfig &config)
{
    for (ModelObject *o : model.objects)
        print.auto_assign_extruders(o);
    print.apply(model, config);
    print.set_status_silent();
    print.process();
}

// The 40 x 40 x 5 mm block of the BF-1 cases: four corner fins.
void bb_block(BbPrint &p, const BbSettings &extra = {})
{
    p.src       = p.model.add_object();
    p.src->name = "block";
    p.src->add_volume(make_cube(40., 40., 5.));
    p.src->add_instance();
    p.src->ensure_on_bed();
    p.config = bb_config(extra);
    bb_process(p.print, p.model, p.config);
}

// The live brim fins' printed footprint at an object layer: the support islands of the support layer there.
ExPolygons bb_live_islands(const PrintObject &po, double print_z)
{
    ExPolygons out;
    for (const SupportLayer *sl : po.support_layers())
        if (std::abs(sl->print_z - print_z) < EPSILON)
            expolygons_append(out, sl->support_islands);
    return union_ex(out);
}

BrimFinsMode bb_mode(const ModelObject &object)
{
    const ConfigOption *opt = object.config.option("brim_fins");
    return opt == nullptr ? BrimFinsMode(-1) : BrimFinsMode(opt->getInt());
}

// The fin layers: those whose brim fin section has a body.
size_t bb_fin_layers(const FinBakeResult &res)
{
    size_t n = 0;
    for (const fins::FinSlice &s : res.brim_slices)
        if (! s.body.empty())
            ++n;
    return n;
}

// Stores `model` as a project and loads it back.
bool bb_round_trip(Model &model, Model &loaded, const char *name)
{
    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string  file   = (tmp_root / name).string();
    DynamicPrintConfig config = bb_config();

    StoreParams store_params;
    store_params.path     = file.c_str();
    store_params.model    = &model;
    store_params.config   = &config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    if (! store_bbs_3mf(store_params))
        return false;

    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool loaded_ok = load_bbs_3mf(file.c_str(), &dst_config, &ctxt, &loaded, &plate_data, &project_presets, &is_bbl_3mf,
                                        &file_version, nullptr,
                                        LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances |
                                            LoadStrategy::Silence);
    release_PlateData_list(plate_data);
    boost::filesystem::remove(file);
    return loaded_ok;
}

} // namespace

// Case 19.
TEST_CASE("Brim fin bake: the mesh slices back to the live sections within one line", "[SupportMaterial][BrimFins][FinBake][slow]")
{
    BbPrint p;
    bb_block(p);
    const PrintObject &po = p.po();
    const double       w  = brimfins::settings_of(po).line_width;

    for (const FinBakeTines tines : { FinBakeTines::OneLine, FinBakeTines::Wide }) {
        DYNAMIC_SECTION((tines == FinBakeTines::OneLine ? "one-line webs" : "wide webs"))
        {
            FinBakeOptions opts;
            opts.tines              = tines;
            const FinBakeResult res = plan_fin_bake(po, opts);
            REQUIRE(res.error.empty());
            CHECK(res.brim_fins_on);
            CHECK_FALSE(res.fins_on);
            CHECK_FALSE(res.walls_on);
            CHECK(res.brim_report.fins_standing == 4);
            CHECK(res.brim_webs > 0);
            // The fins are 2 mm tall: ten 0.2 mm layers.
            CHECK(bb_fin_layers(res) == 10);
            CHECK(fin_bake_part_name(res) == std::string(BRIM_FIN_BAKE_PART_NAME));

            fins::FinMeshReport        mrep;
            const indexed_triangle_set mesh = fins::fin_mesh(res.bands, {}, &mrep);
            CHECK(mrep.closed);
            CHECK(mrep.dropped == 0);
            CHECK(its_num_open_edges(mesh) == 0);

            std::vector<float> zs;
            for (const Layer *l : po.layers())
                zs.push_back(float(l->print_z - 0.5 * l->height));
            const std::vector<ExPolygons> baked = slice_mesh_ex(mesh, zs);
            size_t compared = 0;
            for (size_t i = 0; i < po.layers().size(); ++i) {
                const ExPolygons live = bb_live_islands(po, po.layers()[i]->print_z);
                if (live.empty()) {
                    // Nothing baked where nothing printed live.
                    CHECK(bb_area(baked[i]) < 0.01);
                    continue;
                }
                ++compared;
                // Outside the part: the baked webs run into the part, the live ones end on its outline.
                const ExPolygons &part   = po.layers()[i]->lslices;
                const ExPolygons  b_out  = diff_ex(baked[i], part);
                const ExPolygons  l_out  = diff_ex(live, part);
                INFO("layer " << i << " at z " << po.layers()[i]->print_z);
                // Every live extrusion is in the bake ...
                CHECK(bb_area(diff_ex(l_out, offset_ex(b_out, scaled<float>(0.01)))) < 0.05);
                // ... and the bake is the live sections within one line (a wide web is 2.5 lines across).
                CHECK(bb_area(diff_ex(b_out, offset_ex(l_out, scaled<float>(tines == FinBakeTines::OneLine ? 0.05 : 1.0 * w)))) < 0.05);
                if (tines == FinBakeTines::OneLine) {
                    const double x = bb_area(diff_ex(b_out, l_out)) + bb_area(diff_ex(l_out, b_out));
                    CHECK(x < 0.02 * bb_area(l_out) + 0.05);
                }
            }
            CHECK(compared == 10);
        }
    }
}

// Case 20.
TEST_CASE("Brim fin bake as a part: the body keeps its gap, the webs overlap the part", "[SupportMaterial][BrimFins][FinBake][slow]")
{
    SECTION("the bake settings")
    {
        brimfins::BrimFinSettings s;
        s.gap     = 0.1;
        s.web_gap = 0.;
        const brimfins::BrimFinSettings part = brim_fin_bake_settings(s, FinBakePlacement::PartOfObject);
        CHECK_THAT(part.gap, WithinAbs(FIN_BAKE_PART_MIN_GAP, 1e-9));
        CHECK_THAT(part.web_gap, WithinAbs(0., 1e-9));
        CHECK_THAT(part.web_penetration, WithinAbs(BRIM_FIN_BAKE_WEB_OVERLAP, 1e-9));
        const brimfins::BrimFinSettings obj = brim_fin_bake_settings(s, FinBakePlacement::SeparateObject);
        CHECK_THAT(obj.gap, WithinAbs(0.1, 1e-9));
        CHECK_THAT(obj.web_penetration, WithinAbs(0., 1e-9));
        s.web_gap = 0.1;
        CHECK_THAT(brim_fin_bake_settings(s, FinBakePlacement::PartOfObject).web_gap, WithinAbs(FIN_BAKE_PART_MIN_GAP, 1e-9));
        CHECK_THAT(brim_fin_bake_settings(s, FinBakePlacement::PartOfObject).web_penetration, WithinAbs(0., 1e-9));
        // An attached fin stays attached.
        s.gap = 0.;
        CHECK_THAT(brim_fin_bake_settings(s, FinBakePlacement::PartOfObject).gap, WithinAbs(0., 1e-9));
    }
    for (const char *gap : { "0.1", "0.2" }) {
        DYNAMIC_SECTION("fin gap " << gap)
        {
            BbPrint p;
            bb_block(p, { { "brim_fin_gap", gap } });
            const PrintObject  &po  = p.po();
            const FinBakeResult res = plan_fin_bake(po, FinBakeOptions{});
            REQUIRE(res.error.empty());
            CHECK(res.brim_settings.gap >= FIN_BAKE_PART_MIN_GAP - 1e-9);
            CHECK_THAT(res.brim_sliced_settings.gap, WithinAbs(std::stod(gap), 1e-9));
            size_t web_layers = 0;
            for (size_t i = 0; i < res.brim_slices.size(); ++i) {
                const ExPolygons &part = po.layers()[i]->lslices;
                const fins::FinSlice &s = res.brim_slices[i];
                if (s.body.empty())
                    continue;
                INFO("layer " << i);
                // The body never comes closer than the part's minimum gap.
                CHECK(bb_area(intersection_ex(s.body, offset_ex(part, scaled<float>(FIN_BAKE_PART_MIN_GAP - 0.01)))) < 0.01);
                // The webs run into the part, and so does the band the mesh is built from.
                if (! s.tine_areas.empty()) {
                    ++web_layers;
                    CHECK(bb_area(intersection_ex(s.tine_areas, part)) > 0.05);
                    CHECK(bb_area(intersection_ex(res.bands[i].sections, part)) > 0.1);
                }
            }
            CHECK(web_layers == 10);
        }
    }
    SECTION("a separate object only touches the part")
    {
        BbPrint p;
        bb_block(p);
        FinBakeOptions opts;
        opts.placement          = FinBakePlacement::SeparateObject;
        const FinBakeResult res = plan_fin_bake(p.po(), opts);
        REQUIRE(res.error.empty());
        for (size_t i = 0; i < res.bands.size(); ++i)
            CHECK(bb_area(intersection_ex(res.bands[i].sections, p.po().layers()[i]->lslices)) < 0.01);
    }
}

// Case 21 (and the 3MF and STL the owner asked for).
TEST_CASE("Brim fin bake: the live setting goes off and the object gets one part, saved and exported", "[SupportMaterial][BrimFins][FinBake][3mf][slow]")
{
    BbPrint p;
    bb_block(p, { { "brim_type", "brim_ears" } });
    const size_t        parts_before = p.src->volumes.size();
    const double        volume_before = p.src->mesh().volume();
    FinBakeOptions      opts;
    opts.brim_ears_off      = true;
    const FinBakeResult res = bake_fins(p.po(), opts);
    REQUIRE(res.error.empty());
    CHECK(res.mesh_report.closed);
    CHECK(res.brim_type == btEar);
    CHECK_FALSE(has_baked_brim_fins(*p.src));

    REQUIRE(apply_fin_bake(p.model, *p.src, res, opts) == p.src);
    REQUIRE(p.model.objects.size() == 1);
    CHECK(p.src->volumes.size() == parts_before + 1);
    const ModelVolume *baked = p.src->volumes.back();
    CHECK(baked->is_model_part());
    CHECK(baked->name == std::string(BRIM_FIN_BAKE_PART_NAME));
    CHECK(baked->config.empty());
    CHECK(has_baked_brim_fins(*p.src));
    // Off on the object itself: the print-wide Auto cannot bring the fins back.
    CHECK(bb_mode(*p.src) == bfmOff);
    // The ears would go round the fins' feet: off with the option.
    REQUIRE(p.src->config.option("brim_type") != nullptr);
    CHECK(p.src->config.option("brim_type")->getInt() == int(btNoBrim));
    // The object's exported mesh (STL export) holds the fins.
    CHECK(p.src->mesh().volume() > volume_before + 1.);
    CHECK(p.src->raw_mesh_bounding_box().size().x() > 40. + 2.);

    SECTION("3MF round trip")
    {
        const size_t triangles = baked->mesh().its.indices.size();
        Model loaded;
        REQUIRE(bb_round_trip(p.model, loaded, "brim_fin_bake_part.3mf"));
        REQUIRE(loaded.objects.size() == 1);
        const ModelObject &lo = *loaded.objects.front();
        REQUIRE(lo.volumes.size() == parts_before + 1);
        CHECK(lo.volumes.back()->name == std::string(BRIM_FIN_BAKE_PART_NAME));
        CHECK(lo.volumes.back()->is_model_part());
        CHECK(lo.volumes.back()->mesh().its.indices.size() == triangles);
        CHECK(bb_mode(lo) == bfmOff);
        CHECK(has_baked_brim_fins(lo));
    }
    SECTION("ears kept without the option")
    {
        BbPrint q;
        bb_block(q, { { "brim_type", "brim_ears" } });
        const FinBakeResult r = bake_fins(q.po(), FinBakeOptions{});
        REQUIRE(r.error.empty());
        REQUIRE(apply_fin_bake(q.model, *q.src, r, FinBakeOptions{}) != nullptr);
        CHECK(q.src->config.option("brim_type") == nullptr);
    }
    SECTION("a separate object gets no brim fins of its own")
    {
        BbPrint q;
        bb_block(q);
        FinBakeOptions so;
        so.placement         = FinBakePlacement::SeparateObject;
        const FinBakeResult r = bake_fins(q.po(), so);
        REQUIRE(r.error.empty());
        ModelObject *obj = apply_fin_bake(q.model, *q.src, r, so);
        REQUIRE(obj != nullptr);
        REQUIRE(q.model.objects.size() == 2);
        CHECK(bb_mode(*obj) == bfmOff);
        CHECK(bb_mode(*q.src) == bfmOff);
    }
    SECTION("refused when off or on a raft")
    {
        BbPrint off;
        bb_block(off, { { "brim_fins", "off" } });
        const FinBakeResult r = plan_fin_bake(off.po(), FinBakeOptions{});
        CHECK(r.error.find("off") != std::string::npos);
        BbPrint raft;
        bb_block(raft, { { "raft_layers", "2" } });
        CHECK(plan_fin_bake(raft.po(), FinBakeOptions{}).error.find("raft") != std::string::npos);
    }
}

// Case 22.
TEST_CASE("Brim fin bake: sliced again, the webs join the part's first layer and the body does not", "[SupportMaterial][BrimFins][FinBake][slow]")
{
    // BF-4: both web layouts. Side pair: two flank webs per corner, the gap probed on the bisector between them. Corner
    // tip (the default): one web into each corner along the bisector, the gap probed beside a side instead.
    for (const char *walls : { "classic", "arachne" })
        for (const char *layout : { "side", "corner" }) {
        DYNAMIC_SECTION(walls << " walls, " << layout << " webs")
        {
            const bool side = std::string(layout) == "side";
            BbPrint p;
            bb_block(p, { { "wall_generator", walls }, { "brim_fin_web_layout", layout } });
            const PrintObject  &po  = p.po();
            const FinBakeResult res = bake_fins(po, FinBakeOptions{});
            REQUIRE(res.error.empty());
            const Point                  shift0 = po.instances().front().shift;
            const ExPolygons             part0  = po.layers().front()->lslices;
            const brimfins::BrimFinPlan  plan   = res.brim_plan;
            const double                 gap    = res.brim_settings.gap;
            REQUIRE(apply_fin_bake(p.model, *p.src, res, FinBakeOptions{}) != nullptr);

            // The print-wide brim_fins is still Auto; the object's own Off wins.
            Print again;
            bb_process(again, p.model, p.config);
            REQUIRE(again.objects().size() == 1);
            const PrintObject &po2 = *again.objects().front();
            CHECK(po2.num_printing_regions() == 1);
            CHECK_FALSE(po2.has_brim_fins());
            CHECK(po2.support_layers().empty());
            const Point       d      = shift0 - po2.instances().front().shift;
            const ExPolygons &first  = po2.layers().front()->lslices;
            // One island: the part with its four fins, joined by the webs.
            CHECK(first.size() == 1);
            CHECK(bb_area(first) > bb_area(part0) + 4. * 10.);

            size_t webs = 0;
            for (const brimfins::BrimFinSite &site : plan.sites) {
                for (const brimfins::BrimFinWeb &web : site.webs) {
                    // The middle of the web's gap is solid on every fin layer, the first included.
                    Point m = bb_point(web.anchor + web.dir * (0.5 * gap));
                    m += d;
                    for (size_t i = 0; i < 10; ++i) {
                        INFO("web at layer " << i);
                        CHECK(bb_inside(po2.layers()[i]->lslices, m));
                    }
                    // An extrusion crosses the gap on every fin layer: the slicer printed the web. The box spans the
                    // web's width: Arachne may run its walls along the web's sides rather than down its middle.
                    const Vec2d  u = web.dir, pp(-u.y(), u.x()), mid = web.anchor + u * (0.5 * gap);
                    const double hw = 0.5 * res.tine_width;
                    Polygon      box;
                    for (const Vec2d &v : { Vec2d(mid - u * 0.05 - pp * hw), Vec2d(mid + u * 0.05 - pp * hw), Vec2d(mid + u * 0.05 + pp * hw),
                                            Vec2d(mid - u * 0.05 + pp * hw) })
                        box.points.emplace_back(bb_point(v) + d);
                    if (box.is_clockwise())
                        box.reverse();
                    for (size_t i = 0; i < 10; ++i) {
                        Polylines paths;
                        for (const LayerRegion *r : po2.layers()[i]->regions()) {
                            r->perimeters.collect_polylines(paths);
                            r->fills.collect_polylines(paths);
                        }
                        INFO("web extrusion at layer " << i);
                        CHECK_FALSE(intersection_pl(paths, Polygons{ box }).empty());
                    }
                    ++webs;
                }
                // The body keeps its gap: just off the corner, on its bisector between the two flank webs (Side
                // pair), or 1 mm along a side from the corner, clear of the tip web (Corner tip), nothing is printed
                // on any layer.
                const Vec2d sgn(site.bisector.x() > 0. ? 1. : -1., site.bisector.y() > 0. ? 1. : -1.);
                Point g = bb_point(side ? Vec2d(site.centre + site.bisector * (0.5 * gap)) :
                                          Vec2d(site.centre + Vec2d(-sgn.x() * 1., sgn.y() * 0.5 * gap)));
                g += d;
                for (size_t i = 0; i < 10; ++i) {
                    INFO("gap at the corner, layer " << i);
                    CHECK_FALSE(bb_inside(po2.layers()[i]->lslices, g));
                }
            }
            CHECK(webs == (side ? 8u : 4u));
        }
    }
    SECTION("an attached fin (gap 0) is one with the part")
    {
        BbPrint p;
        bb_block(p, { { "brim_fin_gap", "0" } });
        const FinBakeResult res = bake_fins(p.po(), FinBakeOptions{});
        REQUIRE(res.error.empty());
        CHECK_THAT(res.brim_settings.gap, WithinAbs(0., 1e-9));
        const brimfins::BrimFinPlan plan   = res.brim_plan;
        const Point                 shift0 = p.po().instances().front().shift;
        REQUIRE(apply_fin_bake(p.model, *p.src, res, FinBakeOptions{}) != nullptr);
        Print again;
        bb_process(again, p.model, p.config);
        const PrintObject &po2 = *again.objects().front();
        const Point        d   = shift0 - po2.instances().front().shift;
        CHECK(po2.layers().front()->lslices.size() == 1);
        for (const brimfins::BrimFinSite &site : plan.sites) {
            Point g = bb_point(site.centre + site.bisector * 0.1);
            g += d;
            CHECK(bb_inside(po2.layers().front()->lslices, g));
        }
    }
}

// Case 23. The GUI takes one undo snapshot before apply_fin_bake (FinBakeJob); what it must take back is the new part
// and the switched-off setting of that one object, nothing else. A Model copy is what the snapshot keeps.
TEST_CASE("Brim fin bake: one change of one object, which one snapshot takes back", "[SupportMaterial][BrimFins][FinBake][slow]")
{
    BbPrint p;
    bb_block(p);
    ModelObject *other = p.model.add_object();
    other->name        = "other";
    other->add_volume(make_cube(10., 10., 10.));
    other->add_instance()->set_offset(Vec3d(60., 0., 0.));
    other->ensure_on_bed();
    bb_process(p.print, p.model, p.config);
    const PrintObject *src_po = nullptr;
    for (const PrintObject *o : p.print.objects())
        if (o->model_object()->name == "block")
            src_po = o;
    REQUIRE(src_po != nullptr);
    const FinBakeResult res = bake_fins(*src_po, FinBakeOptions{});
    REQUIRE(res.error.empty());

    const Model snapshot = p.model;
    REQUIRE(apply_fin_bake(p.model, *p.src, res, FinBakeOptions{}) != nullptr);
    REQUIRE(p.model.objects.size() == 2);
    // The source: one more part and brim_fins Off; nothing else in its settings changed.
    CHECK(p.src->volumes.size() == snapshot.objects[0]->volumes.size() + 1);
    t_config_option_keys changed;
    for (const std::string &key : p.src->config.keys()) {
        const ConfigOption *before = snapshot.objects[0]->config.option(key);
        if (before == nullptr || ! (*before == *p.src->config.option(key)))
            changed.push_back(key);
    }
    CHECK(changed == t_config_option_keys{ "brim_fins" });
    // The other object is untouched.
    CHECK(p.model.objects[1]->volumes.size() == 1);
    CHECK(p.model.objects[1]->config.keys() == snapshot.objects[1]->config.keys());

    // Taken back: the setting is the print's again and the part is gone, so the live fins print again.
    p.model = snapshot;
    REQUIRE(p.model.objects.size() == 2);
    CHECK(p.model.objects[0]->volumes.size() == 1);
    CHECK(p.model.objects[0]->config.option("brim_fins") == nullptr);
    Print again;
    bb_process(again, p.model, p.config);
    bool live = false;
    for (const PrintObject *o : again.objects())
        if (o->model_object()->name == "block")
            live = ! o->support_layers().empty();
    CHECK(live);
}
