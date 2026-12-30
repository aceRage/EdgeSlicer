// "No top layers" paint, the paint layer (ModelVolume::open_top_facets): wherever a part's painting is copied, moved to another mesh or
// dropped, it must fare exactly as fuzzy skin paint does. Each case paints both layers alike and compares them.

#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include <libslic3r/CutUtils.hpp>
#include <libslic3r/Format/bbs_3mf.hpp>
#include <libslic3r/Geometry.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/PaintTransfer.hpp>
#include <libslic3r/PartMeshReplace.hpp>
#include <libslic3r/PresetBundle.hpp>
#include <libslic3r/QuadricEdgeCollapse.hpp>
#include <libslic3r/RepairPaint.hpp>
#include <libslic3r/TriangleMesh.hpp>
#include <libslic3r/TriangleSelector.hpp>

#include <boost/filesystem/operations.hpp>

#include <string>
#include <vector>

using namespace Slic3r;

namespace {

double op_area(const ModelVolume &v, const FacetsAnnotation &layer)
{
    const indexed_triangle_set its = layer.get_facets_strict(v, EnforcerBlockerType::OPEN_TOP);
    double                     a   = 0.;
    for (const Vec3i32 &f : its.indices)
        a += 0.5 * double((its.vertices[f[1]] - its.vertices[f[0]]).cross(its.vertices[f[2]] - its.vertices[f[0]]).norm());
    return a;
}

// Fuzzy skin and "No top layers" get the same brush stroke and the same whole facets.
void op_paint(ModelVolume &v)
{
    const indexed_triangle_set &its = v.mesh().its;
    TriangleSelector            selector(v.mesh(), 0.2f);
    selector.resample([](const Vec3f &p) {
        TriangleSelector::SampledState s;
        s.state = p.z() > 9.9f && p.x() > 2.3f && p.x() < 7.1f ? EnforcerBlockerType::OPEN_TOP : EnforcerBlockerType::NONE;
        return s;
    }, 0.2f);
    for (int f = 0; f < int(its.indices.size()); ++f)
        if (its_face_normal(its, f).x() > 0.9f)
            selector.set_facet(f, EnforcerBlockerType::OPEN_TOP);
    REQUIRE(v.fuzzy_skin_facets.set(selector));
    REQUIRE(v.open_top_facets.set(selector));
}

ModelVolume &op_cube(Model &model, bool painted = true)
{
    ModelObject *object = model.add_object();
    object->name        = "cube";
    ModelVolume *volume = object->add_volume(make_cube(10., 10., 10.));
    volume->name        = "cube";
    object->add_instance();
    object->ensure_on_bed();
    if (painted)
        op_paint(*volume);
    return *volume;
}

// The two layers hold the same paint, and there is some.
void op_same(const ModelVolume &v)
{
    CHECK(v.is_open_top_painted());
    CHECK(v.open_top_facets.get_data() == v.fuzzy_skin_facets.get_data());
}

bool op_store(const std::string &path, Model &model, bool bambu = false)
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

bool op_load(const std::string &path, Model &model)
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

TEST_CASE("Open top paint: copies keep it, ids stay out of the G-code's range", "[OpenTopPaint]")
{
    Model        model;
    ModelVolume &v = op_cube(model);
    op_same(v);
    CHECK(model.is_open_top_painted());
    CHECK(model.objects.front()->is_open_top_painted());
    CHECK(v.is_any_painted());
    // The secondary range (ObjectBase::SecondaryId): the label ids in the G-code count the main one only.
    const size_t secondary = size_t(1) << 62;
    CHECK(v.open_top_facets.id().id > secondary);

    SECTION("a model copy, as an undo snapshot makes it")
    {
        Model              copy(model);
        const ModelVolume &c = *copy.objects.front()->volumes.front();
        CHECK(c.open_top_facets.id() == v.open_top_facets.id());
        CHECK(c.open_top_facets.timestamp() == v.open_top_facets.timestamp());
        op_same(c);
        CHECK_FALSE(model_open_top_data_changed(*model.objects.front(), *copy.objects.front()));
        TriangleSelector selector(v.mesh());
        selector.set_facet(0, EnforcerBlockerType::OPEN_TOP);
        copy.objects.front()->volumes.front()->open_top_facets.set(selector);
        CHECK(model_open_top_data_changed(*model.objects.front(), *copy.objects.front()));
    }
    SECTION("a pasted object gets new ids")
    {
        const ModelObject *pasted = model.add_object(*model.objects.front());
        const ModelVolume &c      = *pasted->volumes.front();
        CHECK(c.open_top_facets.id() != v.open_top_facets.id());
        CHECK(c.open_top_facets.id().id > secondary);
        op_same(c);
    }
    SECTION("a part added from a part")
    {
        op_same(*model.objects.front()->add_volume(v));
    }
}

TEST_CASE("Open top paint: painting then erasing everything leaves nothing", "[OpenTopPaint]")
{
    Model        model;
    ModelVolume &v = op_cube(model);
    // What the tool's "Erase all" does.
    TriangleSelector selector(v.mesh());
    selector.deserialize(v.open_top_facets.get_data(), false);
    selector.reset();
    CHECK(v.open_top_facets.set(selector));
    CHECK(v.open_top_facets.empty());
    CHECK_FALSE(v.is_open_top_painted());
    CHECK(v.open_top_facets.get_data() == TriangleSelector::TriangleSplittingData());

    // A brush stroke taken back with the eraser.
    selector.set_facet(3, EnforcerBlockerType::OPEN_TOP);
    v.open_top_facets.set(selector);
    CHECK(v.is_open_top_painted());
    selector.set_facet(3, EnforcerBlockerType::NONE);
    v.open_top_facets.set(selector);
    CHECK_FALSE(v.is_open_top_painted());
}

TEST_CASE("Open top paint: a cut carries it like fuzzy skin paint", "[OpenTopPaint]")
{
    const bool   keep = GENERATE(true, false);
    Model        model;
    ModelVolume &v = op_cube(model);
    const double before = op_area(v, v.open_top_facets);
    CAPTURE(keep);

    ModelObjectCutAttributes attributes = ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower;
    if (keep)
        attributes = attributes | ModelObjectCutAttribute::KeepPaint;
    Cut                    cut(model.objects.front(), 0, Geometry::translation_transform(Vec3d(0, 0, 5.)), attributes);
    const ModelObjectPtrs &halves = cut.perform_with_plane();
    REQUIRE(halves.size() == 2);
    double open = 0., fuzzy = 0.;
    for (const ModelObject *half : halves)
        for (const ModelVolume *part : half->volumes) {
            CHECK(part->open_top_facets.get_data() == part->fuzzy_skin_facets.get_data());
            open += op_area(*part, part->open_top_facets);
            fuzzy += op_area(*part, part->fuzzy_skin_facets);
        }
    CHECK(open == fuzzy);
    if (keep)
        CHECK_THAT(open, Catch::WithinRel(before, 0.05));
    else
        CHECK(open == 0.);
}

TEST_CASE("Open top paint: simplify and repair carry it like fuzzy skin paint", "[OpenTopPaint]")
{
    Model        model;
    ModelObject *object = model.add_object();
    ModelVolume &v      = *object->add_volume(TriangleMesh(its_make_sphere(10., 2. * PI / 40.)));
    object->add_instance();
    TriangleSelector selector(v.mesh());
    for (int f = 0; f < int(v.mesh().its.indices.size()); ++f)
        if (its_face_normal(v.mesh().its, f).z() > 0.6f)
            selector.set_facet(f, EnforcerBlockerType::OPEN_TOP);
    v.fuzzy_skin_facets.set(selector);
    v.open_top_facets.set(selector);
    const double before = op_area(v, v.open_top_facets);

    const RepairPaint::Saved saved(v);
    CHECK(saved.has_painting());
    indexed_triangle_set its = v.mesh().its;
    its_quadric_edge_collapse(its, uint32_t(its.indices.size() / 2));
    v.set_mesh(TriangleMesh(std::move(its)));
    v.reset_extra_facets();
    CHECK_FALSE(v.is_open_top_painted());
    CHECK(RepairPaint::restore(saved, v).carried);
    op_same(v);
    CHECK_THAT(op_area(v, v.open_top_facets), Catch::WithinRel(before, 0.05));
}

TEST_CASE("Open top paint: this paint alone is painting too", "[OpenTopPaint]")
{
    Model        model;
    ModelVolume &v = op_cube(model);
    v.fuzzy_skin_facets.reset();
    CHECK(v.is_any_painted());
    CHECK(RepairPaint::Saved(v).has_painting());
    REQUIRE(v.save_painting().has_value());
    auto         saved  = v.save_painting();
    // restore_painting() looks the new mesh up in the frame it had before it was centred.
    saved->mesh.translate(v.mesh().get_init_shift().cast<float>());
    const double before = op_area(v, v.open_top_facets);
    v.restore_painting(saved);
    CHECK_THAT(op_area(v, v.open_top_facets), Catch::WithinRel(before, 0.05));
}

TEST_CASE("Open top paint: boolean, split, merge and unit change carry it like fuzzy skin paint", "[OpenTopPaint]")
{
    SECTION("resampled onto another mesh, as a mesh boolean does")
    {
        Model        model;
        ModelVolume &v      = op_cube(model);
        ModelVolume &target = *model.objects.front()->add_volume(make_cube(10., 10., 8.));
        target.translate(0., 0., 2.);
        PaintTransfer::transfer({ { &v, v.get_matrix(), 1 } }, target, target.get_matrix(), 1);
        op_same(target);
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
        op_paint(*v);
        const double before = op_area(*v, v->open_top_facets);
        REQUIRE(v->split(1) == 2);
        double after = 0.;
        for (const ModelVolume *part : object->volumes) {
            CHECK(part->open_top_facets.get_data() == part->fuzzy_skin_facets.get_data());
            after += op_area(*part, part->open_top_facets);
        }
        CHECK_THAT(after, Catch::WithinRel(before, 0.01));
    }
    SECTION("split to objects, one part each")
    {
        Model        model;
        ModelVolume &v = op_cube(model);
        op_paint(*model.objects.front()->add_volume(make_cube(10., 10., 10.)));
        ModelObjectPtrs pieces;
        model.objects.front()->split(&pieces);
        REQUIRE(pieces.size() == 2);
        for (const ModelObject *piece : pieces) {
            op_same(*piece->volumes.front());
            CHECK(op_area(*piece->volumes.front(), piece->volumes.front()->open_top_facets) == op_area(v, v.open_top_facets));
        }
    }
    SECTION("merge parts")
    {
        Model model;
        op_cube(model);
        op_paint(*model.objects.front()->add_volume(make_cube(10., 10., 10.)));
        std::vector<int> all{ 0, 1 };
        const ModelObjectPtrs merged = model.objects.front()->merge_volumes(all);
        REQUIRE_FALSE(merged.empty());
        for (const ModelVolume *part : merged.front()->volumes)
            op_same(*part);
    }
    SECTION("convert units")
    {
        Model model;
        op_cube(model);
        ModelObjectPtrs converted;
        model.objects.front()->convert_units(converted, ConversionType::CONV_FROM_INCH, { 0 });
        REQUIRE(converted.size() == 1);
        op_same(*converted.front()->volumes.front());
    }
}

TEST_CASE("Open top paint: an edited CAD body or an outside mesh edit drops it with the rest", "[OpenTopPaint]")
{
    Model        model;
    ModelVolume &v = op_cube(model);
    v.fuzzy_skin_facets.reset();
    CHECK(replace_part_mesh(v, make_cube(10., 10., 12.)));
    CHECK_FALSE(v.is_open_top_painted());
}

TEST_CASE("Open top paint: a project file keeps it, a Bambu one leaves it out", "[OpenTopPaint][3mf]")
{
    const std::string path = (edge_test::snorca_tests_dir() / "open_top_paint.3mf").string();
    boost::filesystem::create_directories(edge_test::snorca_tests_dir());
    Model        model;
    ModelVolume &v = op_cube(model);
    // The other states are kept for a number of layers: a file with them must come back whole.
    TriangleSelector selector(v.mesh());
    selector.deserialize(v.open_top_facets.get_data(), false);
    for (int state = 2; state <= 4; ++state)
        selector.set_facet(state - 2, EnforcerBlockerType(state));
    v.open_top_facets.set(selector);

    SECTION("project")
    {
        REQUIRE(op_store(path, model));
        Model back;
        REQUIRE(op_load(path, back));
        REQUIRE(back.objects.size() == 1);
        const ModelObject &object = *back.objects.front();
        CHECK(object.volumes.front()->open_top_facets.equals(v.open_top_facets));
        CHECK(object.volumes.front()->fuzzy_skin_facets.equals(v.fuzzy_skin_facets));
        for (int state = 2; state <= 4; ++state) {
            CAPTURE(state);
            CHECK(object.volumes.front()->open_top_facets.has_facets(*object.volumes.front(), EnforcerBlockerType(state)));
            CHECK(object.volumes.front()->open_top_facets.get_facets_strict(*object.volumes.front(), EnforcerBlockerType(state)).indices.size() == 1);
        }
    }
    SECTION("two copies, one of them not painted")
    {
        ModelObject *plain = model.add_object(*model.objects.front());
        plain->volumes.front()->open_top_facets.reset();
        REQUIRE(op_store(path, model));
        Model back;
        REQUIRE(op_load(path, back));
        REQUIRE(back.objects.size() == 2);
        CHECK(back.objects[0]->is_open_top_painted());
        CHECK_FALSE(back.objects[1]->is_open_top_painted());
    }
    SECTION("never painted")
    {
        v.open_top_facets.reset();
        REQUIRE(op_store(path, model));
        Model back;
        REQUIRE(op_load(path, back));
        CHECK_FALSE(back.is_open_top_painted());
        CHECK(back.objects.front()->volumes.front()->fuzzy_skin_facets.equals(v.fuzzy_skin_facets));
    }
    SECTION("a damaged string drops the paint of that triangle only")
    {
        // The first two triangle trees end too early, as after a bad edit of the file.
        v.open_top_facets.reset();
        v.open_top_facets.set_triangle_from_string(0, "3");
        v.open_top_facets.set_triangle_from_string(1, "4443");
        v.open_top_facets.set_triangle_from_string(2, "4");
        v.open_top_facets.set_triangle_from_string(3, "paint");
        REQUIRE(op_store(path, model));
        Model back;
        REQUIRE(op_load(path, back));
        const ModelVolume &b = *back.objects.front()->volumes.front();
        // One whole triangle of a face of the cube.
        CHECK_THAT(op_area(b, b.open_top_facets), Catch::WithinAbs(50., 0.01));
        CHECK(b.fuzzy_skin_facets.equals(v.fuzzy_skin_facets));
    }
    SECTION("Bambu 3MF")
    {
        REQUIRE(op_store(path, model, true));
        Model back;
        REQUIRE(op_load(path, back));
        CHECK_FALSE(back.is_open_top_painted());
    }
    boost::filesystem::remove(path);
}

TEST_CASE("Open top paint: next to inset paint in one file", "[OpenTopPaint][3mf]")
{
    const std::string path = (edge_test::snorca_tests_dir() / "open_top_and_inset_paint.3mf").string();
    boost::filesystem::create_directories(edge_test::snorca_tests_dir());
    Model            model;
    ModelVolume     &v = op_cube(model);
    TriangleSelector selector(v.mesh());
    selector.set_facet(1, EnforcerBlockerType::INSET);
    v.inset_facets.set(selector);
    REQUIRE(op_store(path, model));
    Model back;
    REQUIRE(op_load(path, back));
    const ModelVolume &b = *back.objects.front()->volumes.front();
    CHECK(b.open_top_facets.equals(v.open_top_facets));
    CHECK(b.inset_facets.equals(v.inset_facets));
    CHECK_FALSE(b.inset_facets.equals(b.open_top_facets));
    boost::filesystem::remove(path);
}
