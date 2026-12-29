// Painted inset, the paint layer (ModelVolume::inset_facets): wherever a part's painting is copied, moved to another mesh or
// dropped, the inset paint must fare exactly as fuzzy skin paint does. Each case paints both layers alike and compares them.

#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include <libslic3r/ClipperUtils.hpp>
#include <libslic3r/CutUtils.hpp>
#include <libslic3r/Format/bbs_3mf.hpp>
#include <libslic3r/Geometry.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/PaintTransfer.hpp>
#include <libslic3r/PaintedInset.hpp>
#include <libslic3r/PaintedInsetSweep.hpp>
#include <libslic3r/PartMeshReplace.hpp>
#include <libslic3r/PresetBundle.hpp>
#include <libslic3r/QuadricEdgeCollapse.hpp>
#include <libslic3r/RepairPaint.hpp>
#include <libslic3r/TriangleMesh.hpp>
#include <libslic3r/TriangleSelector.hpp>

#include <boost/filesystem/operations.hpp>

#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

double ip_area(const ModelVolume &v, const FacetsAnnotation &layer)
{
    const indexed_triangle_set its = layer.get_facets_strict(v, EnforcerBlockerType::INSET);
    double                     a   = 0.;
    for (const Vec3i32 &f : its.indices)
        a += 0.5 * double((its.vertices[f[1]] - its.vertices[f[0]]).cross(its.vertices[f[2]] - its.vertices[f[0]]).norm());
    return a;
}

// Fuzzy skin and inset get the same brush stroke and the same whole facets.
void ip_paint(ModelVolume &v)
{
    const indexed_triangle_set &its = v.mesh().its;
    TriangleSelector            selector(v.mesh(), 0.2f);
    selector.resample([](const Vec3f &p) {
        TriangleSelector::SampledState s;
        s.state = p.z() > 9.9f && p.x() > 2.3f && p.x() < 7.1f ? EnforcerBlockerType::INSET : EnforcerBlockerType::NONE;
        return s;
    }, 0.2f);
    for (int f = 0; f < int(its.indices.size()); ++f)
        if (its_face_normal(its, f).x() > 0.9f)
            selector.set_facet(f, EnforcerBlockerType::INSET);
    REQUIRE(v.fuzzy_skin_facets.set(selector));
    REQUIRE(v.inset_facets.set(selector));
}

ModelVolume &ip_cube(Model &model, bool painted = true)
{
    ModelObject *object = model.add_object();
    object->name        = "cube";
    ModelVolume *volume = object->add_volume(make_cube(10., 10., 10.));
    volume->name        = "cube";
    object->add_instance();
    object->ensure_on_bed();
    if (painted)
        ip_paint(*volume);
    return *volume;
}

// The two layers hold the same paint, and there is some.
void ip_same(const ModelVolume &v)
{
    CHECK(v.is_inset_painted());
    CHECK(v.inset_facets.get_data() == v.fuzzy_skin_facets.get_data());
}

bool ip_store(const std::string &path, Model &model, bool bambu = false)
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    PlateData          plate;
    plate.plate_index = 0;
    StoreParams sp;
    sp.path     = path.c_str();
    sp.model    = &model;
    sp.config   = &cfg;
    sp.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    sp.bambu_compat = bambu;
    sp.plate_data_list.push_back(&plate);
    return store_bbs_3mf(sp);
}

bool ip_load(const std::string &path, Model &model)
{
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ForwardCompatibilitySubstitutionRule::Enable};
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    const bool loaded = load_bbs_3mf(path.c_str(), &config, &ctxt, &model, &plates, &presets, &is_bbl, &version, nullptr,
                                     LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence);
    release_PlateData_list(plates);
    for (Preset *preset : presets)
        delete preset;
    return loaded;
}

} // namespace

TEST_CASE("Inset paint: copies keep it, ids stay out of the G-code's range", "[InsetPaint]")
{
    Model        model;
    ModelVolume &v = ip_cube(model);
    ip_same(v);
    CHECK(model.is_inset_painted());
    CHECK(model.objects.front()->is_inset_painted());
    CHECK(v.is_any_painted());
    // The secondary range (ObjectBase::SecondaryId): the label ids in the G-code count the main one only.
    const size_t secondary = size_t(1) << 62;
    CHECK(v.inset_facets.id().id > secondary);

    SECTION("a model copy, as an undo snapshot makes it")
    {
        Model              copy(model);
        const ModelVolume &c = *copy.objects.front()->volumes.front();
        CHECK(c.inset_facets.id() == v.inset_facets.id());
        CHECK(c.inset_facets.timestamp() == v.inset_facets.timestamp());
        ip_same(c);
        CHECK_FALSE(model_inset_data_changed(*model.objects.front(), *copy.objects.front()));
        TriangleSelector selector(v.mesh());
        selector.set_facet(0, EnforcerBlockerType::INSET);
        copy.objects.front()->volumes.front()->inset_facets.set(selector);
        CHECK(model_inset_data_changed(*model.objects.front(), *copy.objects.front()));
    }
    SECTION("a pasted object gets new ids")
    {
        const ModelObject *pasted = model.add_object(*model.objects.front());
        const ModelVolume &c      = *pasted->volumes.front();
        CHECK(c.inset_facets.id() != v.inset_facets.id());
        CHECK(c.inset_facets.id().id > secondary);
        ip_same(c);
    }
    SECTION("a part added from a part")
    {
        ip_same(*model.objects.front()->add_volume(v));
    }
}

TEST_CASE("Inset paint: painting then erasing everything leaves nothing", "[InsetPaint]")
{
    Model        model;
    ModelVolume &v = ip_cube(model);
    // What the tool's "Erase all" does.
    TriangleSelector selector(v.mesh());
    selector.deserialize(v.inset_facets.get_data(), false);
    selector.reset();
    CHECK(v.inset_facets.set(selector));
    CHECK(v.inset_facets.empty());
    CHECK_FALSE(v.is_inset_painted());
    CHECK(v.inset_facets.get_data() == TriangleSelector::TriangleSplittingData());

    // A brush stroke taken back with the eraser.
    selector.set_facet(3, EnforcerBlockerType::INSET);
    v.inset_facets.set(selector);
    CHECK(v.is_inset_painted());
    selector.set_facet(3, EnforcerBlockerType::NONE);
    v.inset_facets.set(selector);
    CHECK_FALSE(v.is_inset_painted());
}

TEST_CASE("Inset paint: a cut carries it like fuzzy skin paint", "[InsetPaint]")
{
    const bool   keep = GENERATE(true, false);
    Model        model;
    ModelVolume &v = ip_cube(model);
    const double before = ip_area(v, v.inset_facets);
    CAPTURE(keep);

    ModelObjectCutAttributes attributes = ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower;
    if (keep)
        attributes = attributes | ModelObjectCutAttribute::KeepPaint;
    Cut                    cut(model.objects.front(), 0, Geometry::translation_transform(Vec3d(0, 0, 5.)), attributes);
    const ModelObjectPtrs &halves = cut.perform_with_plane();
    REQUIRE(halves.size() == 2);
    double inset = 0., fuzzy = 0.;
    for (const ModelObject *half : halves)
        for (const ModelVolume *part : half->volumes) {
            CHECK(part->inset_facets.get_data() == part->fuzzy_skin_facets.get_data());
            inset += ip_area(*part, part->inset_facets);
            fuzzy += ip_area(*part, part->fuzzy_skin_facets);
        }
    CHECK(inset == fuzzy);
    if (keep)
        CHECK_THAT(inset, Catch::WithinRel(before, 0.05));
    else
        CHECK(inset == 0.);
}

TEST_CASE("Inset paint: simplify and repair carry it like fuzzy skin paint", "[InsetPaint]")
{
    Model        model;
    ModelObject *object = model.add_object();
    ModelVolume &v      = *object->add_volume(TriangleMesh(its_make_sphere(10., 2. * PI / 40.)));
    object->add_instance();
    TriangleSelector selector(v.mesh());
    for (int f = 0; f < int(v.mesh().its.indices.size()); ++f)
        if (its_face_normal(v.mesh().its, f).z() > 0.6f)
            selector.set_facet(f, EnforcerBlockerType::INSET);
    v.fuzzy_skin_facets.set(selector);
    v.inset_facets.set(selector);
    const double before = ip_area(v, v.inset_facets);

    const RepairPaint::Saved saved(v);
    CHECK(saved.has_painting());
    indexed_triangle_set its = v.mesh().its;
    its_quadric_edge_collapse(its, uint32_t(its.indices.size() / 2));
    v.set_mesh(TriangleMesh(std::move(its)));
    v.reset_extra_facets();
    CHECK_FALSE(v.is_inset_painted());
    CHECK(RepairPaint::restore(saved, v).carried);
    ip_same(v);
    CHECK_THAT(ip_area(v, v.inset_facets), Catch::WithinRel(before, 0.05));
}

TEST_CASE("Inset paint: only inset painted is painting too", "[InsetPaint]")
{
    Model        model;
    ModelVolume &v = ip_cube(model);
    v.fuzzy_skin_facets.reset();
    CHECK(v.is_any_painted());
    CHECK(RepairPaint::Saved(v).has_painting());
    REQUIRE(v.save_painting().has_value());
    auto         saved  = v.save_painting();
    // restore_painting() looks the new mesh up in the frame it had before it was centred.
    saved->mesh.translate(v.mesh().get_init_shift().cast<float>());
    const double before = ip_area(v, v.inset_facets);
    v.restore_painting(saved);
    CHECK_THAT(ip_area(v, v.inset_facets), Catch::WithinRel(before, 0.05));
}

TEST_CASE("Inset paint: boolean, split, merge and unit change carry it like fuzzy skin paint", "[InsetPaint]")
{
    SECTION("resampled onto another mesh, as a mesh boolean does")
    {
        Model        model;
        ModelVolume &v      = ip_cube(model);
        ModelVolume &target = *model.objects.front()->add_volume(make_cube(10., 10., 8.));
        target.translate(0., 0., 2.);
        PaintTransfer::transfer({ { &v, v.get_matrix(), 1 } }, target, target.get_matrix(), 1);
        ip_same(target);
    }
    SECTION("split to parts")
    {
        indexed_triangle_set two = its_make_cube(10., 10., 10.), other = two;
        its_translate(other, Vec3f(20.f, 0.f, 0.f));
        its_merge(two, other);
        Model        model;
        ModelObject *object = model.add_object();
        ModelVolume *v      = object->add_volume(TriangleMesh(two));
        object->add_instance();
        ip_paint(*v);
        const double before = ip_area(*v, v->inset_facets);
        REQUIRE(v->split(1) == 2);
        double after = 0.;
        for (const ModelVolume *part : object->volumes) {
            CHECK(part->inset_facets.get_data() == part->fuzzy_skin_facets.get_data());
            after += ip_area(*part, part->inset_facets);
        }
        CHECK_THAT(after, Catch::WithinRel(before, 0.01));
    }
    SECTION("split to objects, one part each")
    {
        Model        model;
        ModelVolume &v = ip_cube(model);
        ip_paint(*model.objects.front()->add_volume(make_cube(10., 10., 10.)));
        ModelObjectPtrs pieces;
        model.objects.front()->split(&pieces);
        REQUIRE(pieces.size() == 2);
        for (const ModelObject *piece : pieces) {
            ip_same(*piece->volumes.front());
            CHECK(ip_area(*piece->volumes.front(), piece->volumes.front()->inset_facets) == ip_area(v, v.inset_facets));
        }
    }
    SECTION("merge parts")
    {
        Model model;
        ip_cube(model);
        ip_paint(*model.objects.front()->add_volume(make_cube(10., 10., 10.)));
        std::vector<int> all{ 0, 1 };
        const ModelObjectPtrs merged = model.objects.front()->merge_volumes(all);
        REQUIRE_FALSE(merged.empty());
        for (const ModelVolume *part : merged.front()->volumes)
            ip_same(*part);
    }
    SECTION("convert units")
    {
        Model model;
        ip_cube(model);
        ModelObjectPtrs converted;
        model.objects.front()->convert_units(converted, ConversionType::CONV_FROM_INCH, { 0 });
        REQUIRE(converted.size() == 1);
        ip_same(*converted.front()->volumes.front());
    }
}

TEST_CASE("Inset paint: an edited CAD body or an outside mesh edit drops it with the rest", "[InsetPaint]")
{
    Model        model;
    ModelVolume &v = ip_cube(model);
    v.fuzzy_skin_facets.reset();
    CHECK(replace_part_mesh(v, make_cube(10., 10., 12.)));
    CHECK_FALSE(v.is_inset_painted());
}

TEST_CASE("Inset paint: a project file keeps it, a Bambu one leaves it out", "[InsetPaint][3mf]")
{
    const std::string path = (edge_test::snorca_tests_dir() / "inset_paint.3mf").string();
    boost::filesystem::create_directories(edge_test::snorca_tests_dir());
    Model        model;
    ModelVolume &v = ip_cube(model);
    model.objects.front()->config.set_key_value("inset_depth", new ConfigOptionFloat(1.25));
    model.objects.front()->config.set_key_value("inset_edge_wall", new ConfigOptionBool(false));
    model.objects.front()->config.set_key_value("inset_depth_2", new ConfigOptionFloat(2.5));
    model.objects.front()->config.set_key_value("inset_depth_4", new ConfigOptionFloat(0.35));
    // More depths are more states of the same paint.
    TriangleSelector selector(v.mesh());
    selector.deserialize(v.inset_facets.get_data(), false);
    for (int state = 2; state <= 4; ++state)
        selector.set_facet(state - 2, EnforcerBlockerType(state));
    v.inset_facets.set(selector);

    SECTION("project")
    {
        REQUIRE(ip_store(path, model));
        Model back;
        REQUIRE(ip_load(path, back));
        REQUIRE(back.objects.size() == 1);
        const ModelObject &object = *back.objects.front();
        CHECK(object.volumes.front()->inset_facets.equals(v.inset_facets));
        CHECK(object.volumes.front()->fuzzy_skin_facets.equals(v.fuzzy_skin_facets));
        CHECK(object.config.opt_float("inset_depth") == 1.25);
        CHECK(object.config.opt_float("inset_depth_2") == 2.5);
        CHECK(object.config.opt_float("inset_depth_4") == 0.35);
        CHECK_FALSE(object.config.has("inset_depth_3"));
        // Every slot on its triangle still.
        for (int state = 2; state <= 4; ++state) {
            CAPTURE(state);
            CHECK(object.volumes.front()->inset_facets.has_facets(*object.volumes.front(), EnforcerBlockerType(state)));
            CHECK(object.volumes.front()->inset_facets.get_facets_strict(*object.volumes.front(), EnforcerBlockerType(state)).indices.size() == 1);
        }
        CHECK(object.config.option("inset_edge_wall")->getBool() == false);
    }
    SECTION("a pasted object keeps its slots and depths")
    {
        const ModelObject *pasted = model.add_object(*model.objects.front());
        CHECK(pasted->volumes.front()->inset_facets.equals(v.inset_facets));
        CHECK(pasted->config.opt_float("inset_depth_2") == 2.5);
        // Another slot on the same triangle is another painting.
        TriangleSelector other(v.mesh());
        other.deserialize(v.inset_facets.get_data(), false);
        other.set_facet(0, EnforcerBlockerType(3));
        pasted->volumes.front()->inset_facets.set(other);
        CHECK_FALSE(pasted->volumes.front()->inset_facets.equals(v.inset_facets));
    }
    SECTION("two copies, one of them not painted")
    {
        ModelObject *plain = model.add_object(*model.objects.front());
        plain->volumes.front()->inset_facets.reset();
        REQUIRE(ip_store(path, model));
        Model back;
        REQUIRE(ip_load(path, back));
        REQUIRE(back.objects.size() == 2);
        CHECK(back.objects[0]->is_inset_painted());
        CHECK_FALSE(back.objects[1]->is_inset_painted());
    }
    SECTION("never painted")
    {
        v.inset_facets.reset();
        REQUIRE(ip_store(path, model));
        Model back;
        REQUIRE(ip_load(path, back));
        CHECK_FALSE(back.is_inset_painted());
        CHECK(back.objects.front()->volumes.front()->fuzzy_skin_facets.equals(v.fuzzy_skin_facets));
    }
    SECTION("a damaged string drops the paint of that triangle only")
    {
        // The first two triangle trees end too early, as after a bad edit of the file.
        v.inset_facets.reset();
        v.inset_facets.set_triangle_from_string(0, "3");
        v.inset_facets.set_triangle_from_string(1, "4443");
        v.inset_facets.set_triangle_from_string(2, "4");
        v.inset_facets.set_triangle_from_string(3, "paint");
        REQUIRE(ip_store(path, model));
        Model back;
        REQUIRE(ip_load(path, back));
        const ModelVolume &b = *back.objects.front()->volumes.front();
        // One whole triangle of a face of the cube.
        CHECK_THAT(ip_area(b, b.inset_facets), Catch::WithinAbs(50., 0.01));
        CHECK(b.fuzzy_skin_facets.equals(v.fuzzy_skin_facets));
    }
    SECTION("Bambu 3MF")
    {
        REQUIRE(ip_store(path, model, true));
        Model back;
        REQUIRE(ip_load(path, back));
        CHECK_FALSE(back.is_inset_painted());
    }
    boost::filesystem::remove(path);
}

TEST_CASE("Inset paint: the depths of the slots", "[InsetPaint]")
{
    CHECK(PaintedInset::depth_key(1) == std::string("inset_depth"));
    CHECK(PaintedInset::depth_key(2) == std::string("inset_depth_2"));
    CHECK(PaintedInset::depth_key(4) == std::string("inset_depth_4"));
    // A file or preset from before the slots has the first depth only, and that goes for all.
    PrintObjectConfig config;
    for (int slot = 1; slot <= PaintedInset::MAX_SLOTS; ++slot)
        CHECK_THAT(PaintedInset::depth_of_slot(config, slot), Catch::WithinAbs(0.6, 1e-9));
    config.inset_depth.value   = 1.25;
    config.inset_depth_3.value = 2.;
    CHECK_THAT(PaintedInset::depth_of_slot(config, 1), Catch::WithinAbs(1.25, 1e-9));
    CHECK_THAT(PaintedInset::depth_of_slot(config, 2), Catch::WithinAbs(1.25, 1e-9));
    CHECK_THAT(PaintedInset::depth_of_slot(config, 3), Catch::WithinAbs(2., 1e-9));
    CHECK_THAT(PaintedInset::depth_of_slot(config, 4), Catch::WithinAbs(1.25, 1e-9));
    // The slots share the corners on their border: get_facets_strict() numbers them alike for every state.
    Model            model;
    ModelVolume     &v = ip_cube(model, false); // around the origin
    TriangleSelector selector(v.mesh(), 0.2f);
    selector.resample([](const Vec3f &p) {
        TriangleSelector::SampledState s;
        s.leaf_area = 0.5f;
        s.state     = p.z() < 4.9999f ? EnforcerBlockerType::NONE : EnforcerBlockerType(p.x() + 0.3f * p.y() < 1.f ? 1 : 2);
        return s;
    }, 0.2f);
    const indexed_triangle_set one = selector.get_facets_strict(EnforcerBlockerType(1)), two = selector.get_facets_strict(EnforcerBlockerType(2));
    CHECK(one.vertices == two.vertices);
    std::set<int> corners;
    for (const auto &t : one.indices)
        corners.insert({ t[0], t[1], t[2] });
    int shared = 0;
    for (const auto &t : two.indices)
        for (int k = 0; k < 3; ++k)
            shared += corners.count(t[k]) != 0 ? 1 : 0;
    CHECK(shared > 20);
}

TEST_CASE("Inset paint: painted triangles pushed into the part", "[InsetPaint][PaintedInsetSweep]")
{
    using namespace PaintedInset;
    // A square of 10 mm standing at x = 0 that looks to -x, in two triangles.
    std::vector<SweepFace> wall(2);
    wall[0].v = {Vec3d(0, 0, 0), Vec3d(0, 0, 10), Vec3d(0, 10, 10)};
    wall[1].v = {Vec3d(0, 0, 0), Vec3d(0, 10, 10), Vec3d(0, 10, 0)};
    wall[0].id = {0, 1, 2};
    wall[1].id = {0, 2, 3};
    wall[0].normal = wall[1].normal = -Vec3d::UnitX();

    const auto area = [](const Polygons &polygons) {
        double a = 0.;
        for (const ExPolygon &e : union_ex(polygons))
            a += e.area();
        return a * SCALING_FACTOR * SCALING_FACTOR;
    };
    SECTION("the section of the square is a bar of the depth")
    {
        const std::vector<double>   heights{-0.5, 0.1, 5., 9.9, 10.5};
        const std::vector<Polygons> cuts = sections(wall.size(), [&](size_t i, const AddSolid &add) { add(prism(wall[i], 0., 0.6)); }, heights, [] {});
        REQUIRE(cuts.size() == heights.size());
        CHECK(cuts.front().empty());
        CHECK(cuts.back().empty());
        for (size_t h = 1; h < 4; ++h)
            CHECK_THAT(area(cuts[h]), Catch::WithinAbs(6., 0.001));
    }
    SECTION("a flat piece has the same normal at every corner and four open edges")
    {
        for (const std::array<Vec3d, 3> &corners : corner_normals(wall))
            for (const Vec3d &n : corners)
                CHECK_THAT((n + Vec3d::UnitX()).norm(), Catch::WithinAbs(0., 1e-9));
        const std::vector<SweepEdge> edges = open_edges(wall);
        REQUIRE(edges.size() == 4);
        for (const SweepEdge &edge : edges) {
            // Away from the middle of the square, in its plane.
            CHECK_THAT(edge.outward.x(), Catch::WithinAbs(0., 1e-9));
            CHECK((0.5 * (edge.a + edge.b) - Vec3d(0, 5, 5)).dot(edge.outward) > 4.9);
        }
    }
    SECTION("no gap between two walls of an inside corner")
    {
        // The second wall goes off to -x at y = 10 and looks to -y: the part is behind both.
        std::vector<SweepFace> faces = wall;
        SweepFace              a, b;
        a.v = {Vec3d(0, 10, 0), Vec3d(0, 10, 10), Vec3d(-10, 10, 10)};
        b.v = {Vec3d(0, 10, 0), Vec3d(-10, 10, 10), Vec3d(-10, 10, 0)};
        a.id = {3, 2, 4};
        b.id = {3, 4, 5};
        a.normal = b.normal = -Vec3d::UnitY();
        faces.push_back(a);
        faces.push_back(b);
        const auto normals = corner_normals(faces);
        const auto cuts    = sections(faces.size(), [&](size_t i, const AddSolid &add) {
            add(prism(faces[i], 0., 1.));
            for (const ConvexSolid &solid : skewed_prism(faces[i], normals[i], 1.))
                add(solid);
        }, {5.}, [] {});
        const ExPolygons joined = union_ex(cuts.front());
        REQUIRE(joined.size() == 1);
        // The two bars, and part of the square millimetre between them; never deeper than the depth.
        CHECK(area(cuts.front()) > 20.2);
        CHECK(area(cuts.front()) < 21.);
        for (const Point &p : joined.front().contour.points) {
            CHECK(unscale<double>(p.x()) < 1. + 1e-3);
            CHECK(unscale<double>(p.y()) < 11. + 1e-3);
        }
    }
}
