// Overhang fin walls baked into real geometry (libslic3r/Support/FinBake.hpp, tests/design_overhang_fin_walls.md
// PR 5, unit tests 20-23).
//
// The gate is the parity oracle: the mesh, sliced at the object's own layer heights, gives back the sections the
// live walls print, within 2 % of the area on every layer, with every end tine on its own layer only (a level
// ledge Auto and Full, diamond cutouts, a 45 degree chamfer with tines, the inverted cone's radial rows). Then:
// baked as a part of the object and sliced again with the live walls off, the object's layers are the part plus
// those sections and the tines fuse; the Wide option widens the one-bead tips without closing the gap; a 3MF round
// trip; everything in one apply_fin_bake call (what the one undo snapshot holds) with the live walls off after it.
//
// Credit: the technique is Slant3D's designed-in supports, as specified by Support Fins (gittrahan/support-fins,
// printfins.com, MIT); EdgeSlicer's own implementation.

#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include <algorithm>
#include <chrono>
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
#include "libslic3r/Support/FinBake.hpp"
#include "libslic3r/Support/FinMesh.hpp"
#include "libslic3r/Support/FinWalls.hpp"
#include "libslic3r/Support/Fins.hpp"
#include "libslic3r/Support/SupportLayer.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleMeshSlicer.hpp"
#include "libslic3r/Utils.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

double fwb_area(const ExPolygons &expolys)
{
    double a = 0.;
    for (const ExPolygon &e : expolys)
        a += e.area();
    return unscaled(unscaled(a));
}

bool fwb_inside(const ExPolygons &islands, const Point &p)
{
    return std::any_of(islands.begin(), islands.end(), [&p](const ExPolygon &e) { return e.contains(p); });
}

using FwbSettings = std::vector<std::pair<std::string, std::string>>;

DynamicPrintConfig fwb_config(const FwbSettings &extra = {})
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "enable_support", "0" },
        { "support_fins", "off" },
        { "support_fin_walls", "auto" },
        { "support_threshold_angle", "30" },
        { "elefant_foot_compensation", "0" },
    });
    for (const auto &kv : extra)
        config.set_deserialize_strict(kv.first, kv.second);
    return config;
}

// tests/data/fins: fin_walls_ledge.stl (a 10 x 30 mm post under a 30 x 30 mm slab, a level ledge), fin_walls_chamfer.stl
// (a 45 degree chamfered underside, tined rows), fin_walls_cone.stl (an inverted 45 degree cone, radial rows).
struct FwbCase
{
    const char *name;
    const char *stl;
    FwbSettings extra;
    bool        tined   = false;
    bool        windows = false;
    bool        curved  = false;
};

const FwbCase FWB_LEDGE{ "ledge, Auto", "fin_walls_ledge.stl", {} };
const FwbCase FWB_LEDGE_FULL{ "ledge, Full", "fin_walls_ledge.stl", { { "support_fin_walls", "full" } } };
const FwbCase FWB_LEDGE_DIAMOND{ "ledge, Auto, diamond cutouts", "fin_walls_ledge.stl", { { "support_fin_wall_cutouts", "diamond" } }, false, true };
const FwbCase FWB_CHAMFER{ "chamfer, Auto", "fin_walls_chamfer.stl", { { "support_threshold_angle", "50" } }, true };
const FwbCase FWB_CONE{ "inverted cone, Auto", "fin_walls_cone.stl", { { "support_threshold_angle", "50" } }, true, false, true };
const FwbCase FWB_CONE_DIAMOND{ "inverted cone, Auto, diamond cutouts", "fin_walls_cone.stl",
                                { { "support_threshold_angle", "50" }, { "support_fin_wall_cutouts", "diamond" } }, true, true, true };

struct FwbPrint
{
    Model              model;
    Print              print;
    DynamicPrintConfig config;
    const PrintObject &po() const { return *print.objects().front(); }
};

void fwb_process(Print &print, Model &model, const DynamicPrintConfig &config)
{
    for (ModelObject *o : model.objects)
        print.auto_assign_extruders(o);
    print.apply(model, config);
    print.set_status_silent();
    print.process();
}

ModelObject *fwb_slice(FwbPrint &p, const FwbCase &c, const FwbSettings &more = {})
{
    TriangleMesh      mesh;
    const std::string path = std::string(TEST_DATA_DIR) + "/fins/" + c.stl;
    REQUIRE(mesh.ReadSTLFile(path.c_str()));
    ModelObject *object = p.model.add_object();
    object->name        = std::string(c.stl).substr(0, std::string(c.stl).size() - 4);
    object->add_volume(std::move(mesh));
    object->add_instance();
    object->ensure_on_bed();
    FwbSettings all = c.extra;
    all.insert(all.end(), more.begin(), more.end());
    p.config = fwb_config(all);
    fwb_process(p.print, p.model, p.config);
    return object;
}

int fwb_mode(const ModelObject &object, const char *key)
{
    const ConfigOption *opt = object.config.option(key);
    return opt == nullptr ? -1 : opt->getInt();
}

// The live walls' printed footprint at an object layer (the support islands there; supports and fins are off).
ExPolygons fwb_live_islands(const PrintObject &po, double print_z)
{
    ExPolygons out;
    for (const SupportLayer *sl : po.support_layers())
        if (std::abs(sl->print_z - print_z) < EPSILON)
            expolygons_append(out, sl->support_islands);
    return union_ex(out);
}

// The worst per-layer symmetric difference of two section stacks relative to the first, over layers whose first
// section is over 1 mm^2; the summed one in `total`.
double fwb_worst_xor(const std::vector<ExPolygons> &want, const std::vector<ExPolygons> &got, double &total, size_t &layers,
                     size_t *worst_layer = nullptr)
{
    double worst = 0., sum_x = 0., sum_a = 0.;
    layers = 0;
    for (size_t i = 0; i < want.size() && i < got.size(); ++i) {
        const double a = fwb_area(want[i]);
        const double x = fwb_area(diff_ex(want[i], got[i])) + fwb_area(diff_ex(got[i], want[i]));
        sum_a += a;
        sum_x += x;
        if (a > 1.) {
            ++layers;
            if (x / a > worst && worst_layer != nullptr)
                *worst_layer = i;
            worst = std::max(worst, x / a);
        }
    }
    total = sum_a > 0. ? sum_x / sum_a : 0.;
    return worst;
}

std::vector<float> fwb_mid_layers(const PrintObject &po)
{
    std::vector<float> zs;
    for (const Layer *l : po.layers())
        zs.push_back(float(l->print_z - 0.5 * l->height));
    return zs;
}

// The middle of a tine's gap: the tine runs from inside the wall to tine_depth into the part.
Point fwb_tine_gap_mid(const Polyline &tine, double tine_depth, double gap)
{
    const Vec2d a = unscaled(tine.first_point()), b = unscaled(tine.last_point());
    const Vec2d u = (b - a).normalized();
    const Vec2d m = b - u * (tine_depth + 0.5 * gap);
    return Point(scaled(m.x()), scaled(m.y()));
}

// Test 20: the baked mesh re-sliced against the planned and the live sections.
void fwb_check_parity(const FwbCase &c)
{
    FwbPrint p;
    fwb_slice(p, c);
    const PrintObject &po = p.po();
    REQUIRE(! po.support_layers().empty());

    FinBakeOptions opts;
    opts.tines = FinBakeTines::OneLine;
    const auto          t0  = std::chrono::steady_clock::now();
    const FinBakeResult res = plan_fin_bake(po, opts);
    const double        ms  = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    // How long the dialog's preview takes on the UI thread (the design's PR 5 note).
    WARN(c.name << ": plan_fin_bake " << ms << " ms, " << res.walls.size() << " walls, " << res.wall_tines << " tines, "
                << res.wall_report.windows << " windows");
    REQUIRE(res.error.empty());
    CHECK(res.walls_on);
    CHECK(! res.fins_on);
    CHECK(res.plan.fins.empty());
    REQUIRE(! res.walls.empty());
    CHECK(res.gap == res.sliced_gap);
    if (c.tined)
        REQUIRE(res.wall_tines > 0);
    if (c.windows)
        REQUIRE(res.wall_report.windows > 0);
    if (c.curved)
        CHECK(res.wall_report.curved_regions > 0);
    CHECK(res.tines == res.wall_tines);

    fins::FinMeshReport        mrep;
    const indexed_triangle_set mesh = fins::fin_mesh(res.bands, {}, &mrep);
    WARN(c.name << ": mesh " << mrep.prisms << " prisms, " << mrep.healed << " healed, " << mrep.triangles << " triangles, "
                << (mrep.unioned ? "unioned" : "not unioned"));
    CHECK(mrep.closed);
    CHECK(mrep.dropped == 0);
    CHECK(its_num_open_edges(mesh) == 0);

    const std::vector<ExPolygons> baked = slice_mesh_ex(mesh, fwb_mid_layers(po));
    const double                  w     = fins::settings_of(po).line_width;
    std::vector<ExPolygons>       planned, live;
    for (size_t i = 0; i < po.layers().size(); ++i) {
        const fins::WallSlice &s = res.wall_slices[i];
        ExPolygons sec = fins::printable_fin_islands(s.body, i == 0 ? res.first_layer_line_width : w);
        expolygons_append(sec, s.tip_areas);
        expolygons_append(sec, s.tine_areas);
        planned.emplace_back(union_ex(sec));
        live.emplace_back(fwb_live_islands(po, po.layers()[i]->print_z));
    }
    double total = 0.;
    size_t layers = 0, worst = 0;
    {
        const double worst_planned = fwb_worst_xor(planned, baked, total, layers, &worst);
        INFO("planned: worst layer " << worst << " at z " << po.layers()[worst]->print_z << ", " << worst_planned);
        CHECK(worst_planned < 0.02);
        CHECK(total < 0.01);
        CHECK(layers > 5);
    }
    {
        const double worst_live = fwb_worst_xor(live, baked, total, layers, &worst);
        WARN(c.name << ": parity, worst layer " << 100. * worst_live << " % (z " << po.layers()[worst]->print_z << "), all layers "
                    << 100. * total << " %, over " << layers << " layers");
        CHECK(worst_live < 0.02);
        CHECK(total < 0.01);
    }
    // Every tine is in the mesh on its own layer, and its gap is open on the layer below (never a tine layer).
    const fins::FinSettings st = fins::settings_of(po);
    size_t tines = 0;
    for (size_t i = 1; i < res.wall_slices.size(); ++i)
        for (size_t k = 0; k < res.wall_slices[i].tines.size(); ++k) {
            INFO("tine layer at z " << po.layers()[i]->print_z);
            const Point m = fwb_tine_gap_mid(res.wall_slices[i].tines[k], st.tine_depth, res.gap);
            CHECK(fwb_area(diff_ex(ExPolygons{ res.wall_slices[i].tine_areas[k] }, baked[i])) < 0.01);
            CHECK(fwb_inside(baked[i], m));
            CHECK(! fwb_inside(baked[i - 1], m));
            ++tines;
        }
    if (c.tined)
        CHECK(tines == res.wall_tines);
}

// Stores `model` as a project and loads it back.
bool fwb_round_trip(Model &model, const DynamicPrintConfig &config_in, Model &loaded, const char *name)
{
    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string  file   = (tmp_root / name).string();
    DynamicPrintConfig config = config_in;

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

indexed_triangle_set fwb_world(const ModelObject &object, const ModelVolume *only = nullptr)
{
    indexed_triangle_set out;
    for (const ModelVolume *v : object.volumes) {
        if (only != nullptr && v != only)
            continue;
        indexed_triangle_set its = v->mesh().its;
        its_transform(its, object.instances.front()->get_matrix() * v->get_matrix(), true);
        its_merge(out, its);
    }
    return out;
}

} // namespace

TEST_CASE("Fin walls bake: the mesh slices back to the live walls, a level ledge", "[SupportMaterial][Fins][FinWalls][Bake]")
{
    fwb_check_parity(FWB_LEDGE);
}

TEST_CASE("Fin walls bake: the mesh slices back to the live walls, Full, cutouts, tines and radial rows",
          "[SupportMaterial][Fins][FinWalls][Bake][slow]")
{
    for (const FwbCase *c : { &FWB_LEDGE_FULL, &FWB_LEDGE_DIAMOND, &FWB_CHAMFER, &FWB_CONE, &FWB_CONE_DIAMOND }) {
        DYNAMIC_SECTION(c->name)
        {
            fwb_check_parity(*c);
        }
    }
}

TEST_CASE("Fin walls bake: wide tips and tines cover the live ones and keep the gap", "[SupportMaterial][Fins][FinWalls][Bake]")
{
    for (const FwbCase *c : { &FWB_LEDGE, &FWB_CHAMFER }) {
        DYNAMIC_SECTION(c->name)
        {
            FwbPrint p;
            fwb_slice(p, *c);
            const PrintObject &po = p.po();
            FinBakeOptions     one_line;
            one_line.tines = FinBakeTines::OneLine;
            const FinBakeResult live = plan_fin_bake(po, one_line);
            const FinBakeResult wide = plan_fin_bake(po, FinBakeOptions{});
            REQUIRE(live.error.empty());
            REQUIRE(wide.error.empty());
            REQUIRE(live.bands.size() == wide.bands.size());
            const fins::FinSettings st = fins::settings_of(po);
            double a_live = 0., a_wide = 0., tips = 0.;
            for (size_t i = 0; i < wide.bands.size(); ++i) {
                INFO("layer " << i << " at z " << po.layers()[i]->print_z);
                a_live += fwb_area(live.bands[i].sections);
                a_wide += fwb_area(wide.bands[i].sections);
                tips += fwb_area(wide.slices[i].tip_areas);
                // Everything the live walls print, and more.
                CHECK(fwb_area(diff_ex(live.bands[i].sections, wide.bands[i].sections)) < 0.01);
                // The walls and their widened tips keep the gap off the part on this layer and the next; only the tines
                // cross it.
                ExPolygons part = po.layers()[i]->lslices;
                if (i + 1 < po.layers().size())
                    expolygons_append(part, po.layers()[i + 1]->lslices);
                ExPolygons walls = wide.bands[i].sections;
                if (! wide.slices[i].tines.empty())
                    walls = diff_ex(walls, offset_ex(wide.slices[i].tine_areas, scaled<float>(wide.tine_width)));
                CHECK(fwb_area(intersection_ex(walls, offset_ex(union_ex(part), scaled<float>(st.gap - 0.02)))) < 5e-3);
            }
            CHECK(tips > 1.);
            CHECK(a_wide > a_live + 0.1 * tips);
        }
    }
}

TEST_CASE("Fin walls bake as a part of the object: re-sliced with the live walls off, the walls are there and the tines fuse",
          "[SupportMaterial][Fins][FinWalls][Bake]")
{
    for (const FwbCase *c : { &FWB_LEDGE, &FWB_CHAMFER }) {
        DYNAMIC_SECTION(c->name)
        {
            FwbPrint     p;
            ModelObject *src = fwb_slice(p, *c);
            const PrintObject &po = p.po();
            const FinBakeOptions opts;
            const FinBakeResult  res = bake_fins(po, opts);
            REQUIRE(res.error.empty());
            CHECK(res.mesh_report.closed);
            std::vector<ExPolygons> part;
            std::vector<double>     zs;
            for (const Layer *l : po.layers()) {
                part.push_back(l->lslices);
                zs.push_back(l->print_z);
            }
            const Point shift0 = po.instances().front().shift;

            REQUIRE(apply_fin_bake(p.model, *src, res, opts) == src);
            REQUIRE(src->volumes.size() == 2);
            CHECK(src->volumes.back()->name == FIN_BAKE_PART_NAME);
            CHECK(src->volumes.back()->config.empty());
            // Test 23: the live walls are off, and the fins (off in the slice) were left alone.
            CHECK(fwb_mode(*src, "support_fin_walls") == int(sfwOff));
            CHECK(fwb_mode(*src, "support_fins") == -1);

            Print again;
            fwb_process(again, p.model, p.config);
            const PrintObject &po2 = *again.objects().front();
            CHECK(po2.num_printing_regions() == 1);
            CHECK(po2.support_layers().empty());
            CHECK(po2.fin_wall_plan() == nullptr);
            REQUIRE(po2.layers().size() == zs.size());
            const Point d = shift0 - po2.instances().front().shift;

            std::vector<ExPolygons> want, got;
            for (size_t i = 0; i < zs.size(); ++i) {
                CHECK(std::abs(po2.layers()[i]->print_z - zs[i]) < EPSILON);
                ExPolygons w = part[i];
                expolygons_append(w, res.bands[i].sections);
                w = union_ex(w);
                for (ExPolygon &e : w)
                    e.translate(d);
                want.push_back(std::move(w));
                got.push_back(po2.layers()[i]->lslices);
            }
            double total = 0.;
            size_t layers = 0;
            CHECK(fwb_worst_xor(want, got, total, layers) < 0.02);
            CHECK(total < 0.01);

            // The tines fuse into the part on their layer; the gap is open on the layer below.
            const fins::FinSettings st = fins::settings_of(po);
            size_t fused = 0;
            for (size_t i = 1; i < zs.size(); ++i)
                for (const Polyline &tine : res.wall_slices[i].tines) {
                    Point m = fwb_tine_gap_mid(tine, st.tine_depth, res.gap);
                    m += d;
                    INFO("tine at z " << zs[i]);
                    CHECK(fwb_inside(got[i], m));
                    CHECK(! fwb_inside(got[i - 1], m));
                    ++fused;
                }
            CHECK(fused == res.wall_tines);
            if (c->tined)
                CHECK(fused > 0);
        }
    }
}

TEST_CASE("Fin walls bake as a separate object: the tines stop at the part, no walls on the walls", "[SupportMaterial][Fins][FinWalls][Bake]")
{
    FwbPrint     p;
    ModelObject *src = fwb_slice(p, FWB_CHAMFER);
    const PrintObject &po = p.po();
    FinBakeOptions opts;
    opts.placement = FinBakePlacement::SeparateObject;
    const FinBakeResult res = bake_fins(po, opts);
    REQUIRE(res.error.empty());
    REQUIRE(res.wall_tines > 0);
    double overlap = 0.;
    for (size_t i = 0; i < res.bands.size(); ++i)
        overlap += fwb_area(intersection_ex(res.bands[i].sections, po.layers()[i]->lslices));
    CHECK(overlap < 0.05);

    ModelObject *walls_obj = apply_fin_bake(p.model, *src, res, opts);
    REQUIRE(walls_obj != nullptr);
    REQUIRE(p.model.objects.size() == 2);
    CHECK(fwb_mode(*src, "support_fin_walls") == int(sfwOff));
    CHECK(fwb_mode(*walls_obj, "support_fin_walls") == int(sfwOff));
    CHECK(fwb_mode(*walls_obj, "support_fins") == int(sfmOff));
    CHECK(walls_obj->config.option("enable_support")->getBool() == false);

    Print again;
    fwb_process(again, p.model, p.config);
    REQUIRE(again.objects().size() == 2);
    for (const PrintObject *o : again.objects()) {
        INFO(o->model_object()->name);
        CHECK(o->support_layers().empty());
        CHECK(! o->layers().empty());
    }
}

TEST_CASE("Fin walls bake survives a 3MF round trip", "[SupportMaterial][Fins][FinWalls][Bake][3mf]")
{
    for (int placement = 0; placement < 2; ++placement) {
        DYNAMIC_SECTION((placement == 0 ? "as a part" : "as a separate object"))
        {
            FwbPrint     p;
            ModelObject *src = fwb_slice(p, FWB_LEDGE_DIAMOND);
            FinBakeOptions opts;
            opts.placement = placement == 0 ? FinBakePlacement::PartOfObject : FinBakePlacement::SeparateObject;
            const FinBakeResult res = bake_fins(p.po(), opts);
            REQUIRE(res.error.empty());
            ModelObject *target = apply_fin_bake(p.model, *src, res, opts);
            REQUIRE(target != nullptr);
            const ModelVolume  *baked     = placement == 0 ? src->volumes.back() : target->volumes.front();
            const size_t        triangles = baked->mesh().its.indices.size();
            const BoundingBoxf3 before    = bounding_box(placement == 0 ? fwb_world(*src, baked) : fwb_world(*target));

            Model loaded;
            REQUIRE(fwb_round_trip(p.model, p.config, loaded, placement == 0 ? "fin_walls_bake_part.3mf" : "fin_walls_bake_object.3mf"));
            REQUIRE(loaded.objects.size() == size_t(placement == 0 ? 1 : 2));
            const ModelObject &lsrc = *loaded.objects.front();
            CHECK(lsrc.name == "fin_walls_ledge");
            CHECK(fwb_mode(lsrc, "support_fin_walls") == int(sfwOff));
            const ModelVolume *lbaked = nullptr;
            if (placement == 0) {
                REQUIRE(lsrc.volumes.size() == 2);
                lbaked = lsrc.volumes[1];
                CHECK(lbaked->is_model_part());
                CHECK(lbaked->name == FIN_BAKE_PART_NAME);
            } else {
                const ModelObject &lwalls = *loaded.objects[1];
                CHECK(lwalls.name == "fin_walls_ledge fins");
                CHECK(fwb_mode(lwalls, "support_fin_walls") == int(sfwOff));
                CHECK(lwalls.config.option("enable_support")->getBool() == false);
                lbaked = lwalls.volumes.front();
            }
            CHECK(lbaked->mesh().its.indices.size() == triangles);
            CHECK(its_num_open_edges(lbaked->mesh().its) == 0);
            const BoundingBoxf3 after = bounding_box(placement == 0 ? fwb_world(lsrc, lbaked) : fwb_world(*loaded.objects[1]));
            CHECK((before.min - after.min).norm() < 1e-3);
            CHECK((before.max - after.max).norm() < 1e-3);
        }
    }
}

// Test 22 (proxy): the job takes one undo snapshot and then calls apply_fin_bake once (FinBakeJob::finalize). Every
// model change of the bake - the new part, both live switches off - happens in that one call, so the model as it was
// before it (what the snapshot holds) has none of them, and the model after it has all of them.
TEST_CASE("Fin walls bake: fins and walls bake together in one model change", "[SupportMaterial][Fins][FinWalls][Bake][slow]")
{
    // A cube balanced on its edge at 50 degrees: tined walls under its undersides and edge fins beside it.
    FwbPrint     p;
    ModelObject *src  = p.model.add_object();
    src->name         = "tilted_cube";
    TriangleMesh cube = make_cube(20., 20., 20.);
    cube.translate(-10.f, -10.f, -10.f);
    cube.rotate_x(float(M_PI / 4.));
    src->add_volume(std::move(cube));
    src->add_instance();
    src->ensure_on_bed();
    p.config = fwb_config({ { "support_fins", "auto" }, { "support_threshold_angle", "50" } });
    fwb_process(p.print, p.model, p.config);
    const PrintObject &po = p.po();

    const FinBakeOptions opts;
    const FinBakeResult  res = bake_fins(po, opts);
    REQUIRE(res.error.empty());
    CHECK(res.fins_on);
    CHECK(res.walls_on);
    REQUIRE(! res.plan.fins.empty());
    REQUIRE(! res.walls.empty());
    CHECK(res.tines > res.wall_tines);
    CHECK(res.mesh_report.closed);
    // The walls keep out of the fins in the bake as they do live.
    const std::shared_ptr<const fins::WallPlan> live = po.fin_wall_plan();
    REQUIRE(live != nullptr);
    double wall_area = 0.;
    for (size_t i = 0; i < res.wall_slices.size() && i < live->slices.size(); ++i) {
        wall_area += fwb_area(res.wall_slices[i].body);
        CHECK_THAT(fwb_area(res.wall_slices[i].body), WithinAbs(fwb_area(live->slices[i].body), 1e-3));
    }
    CHECK(wall_area > 10.);

    const Model before(p.model);
    REQUIRE(apply_fin_bake(p.model, *src, res, opts) == src);
    CHECK(src->volumes.size() == 2);
    CHECK(fwb_mode(*src, "support_fins") == int(sfmOff));
    CHECK(fwb_mode(*src, "support_fin_walls") == int(sfwOff));
    REQUIRE(before.objects.size() == 1);
    CHECK(before.objects.front()->volumes.size() == 1);
    CHECK(fwb_mode(*before.objects.front(), "support_fins") == -1);
    CHECK(fwb_mode(*before.objects.front(), "support_fin_walls") == -1);

    // Test 23: sliced again, nothing prints live.
    Print again;
    fwb_process(again, p.model, p.config);
    CHECK(again.objects().front()->support_layers().empty());
}

TEST_CASE("Fin walls bake: the part's minimum gap and the refusals", "[SupportMaterial][Fins][FinWalls][Bake]")
{
    SECTION("a fin gap under the part's minimum: the walls keep the part's gap")
    {
        FwbPrint p;
        fwb_slice(p, FWB_LEDGE, { { "support_fin_gap", "0.1" } });
        const PrintObject  &po  = p.po();
        const FinBakeResult res = plan_fin_bake(po, FinBakeOptions{});
        REQUIRE(res.error.empty());
        REQUIRE(! res.walls.empty());
        CHECK_THAT(res.sliced_gap, WithinAbs(0.1, 1e-9));
        CHECK_THAT(res.gap, WithinAbs(FIN_BAKE_PART_MIN_GAP, 1e-9));
        for (size_t i = 0; i < res.bands.size(); ++i) {
            INFO("layer " << i);
            CHECK(fwb_area(intersection_ex(res.bands[i].sections, offset_ex(po.layers()[i]->lslices, scaled<float>(FIN_BAKE_PART_MIN_GAP - 0.01)))) < 0.01);
        }
    }
    SECTION("fins and walls off")
    {
        FwbPrint p;
        fwb_slice(p, FWB_LEDGE, { { "support_fin_walls", "off" } });
        const FinBakeResult res = bake_fins(p.po(), {});
        CHECK(res.mesh.indices.empty());
        CHECK(res.error.find("off") != std::string::npos);
    }
    SECTION("a raft")
    {
        FwbPrint p;
        fwb_slice(p, FWB_LEDGE, { { "raft_layers", "2" } });
        const FinBakeResult res = bake_fins(p.po(), {});
        CHECK(res.mesh.indices.empty());
        CHECK(res.error.find("raft") != std::string::npos);
    }
    SECTION("no overhang to hold")
    {
        FwbPrint     p;
        ModelObject *object = p.model.add_object();
        object->name        = "cube";
        object->add_volume(make_cube(10., 10., 10.));
        object->add_instance();
        object->ensure_on_bed();
        p.config = fwb_config();
        fwb_process(p.print, p.model, p.config);
        const FinBakeResult res = bake_fins(p.po(), {});
        CHECK(res.mesh.indices.empty());
        CHECK(res.error.find("fin wall") != std::string::npos);
    }
}
