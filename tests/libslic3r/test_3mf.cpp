#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Format/3mf.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Format/STL.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"
#include "libslic3r/PNGReadWrite.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/ProjectSwapGuard.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Utils.hpp"

#include "libslic3r/Zipper.hpp"
#include "libslic3r/miniz_extension.hpp"

#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <thread>

#ifndef _WIN32
#include <unistd.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace Slic3r;

SCENARIO("Reading 3mf file", "[3mf]") {
    GIVEN("umlauts in the path of the file") {
        Model model;
        WHEN("3mf model is read") {
        	std::string path = std::string(TEST_DATA_DIR) + "/test_3mf/Geräte/Büchse.3mf";
        	DynamicPrintConfig config;
            ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Disable };
            bool ret = load_3mf(path.c_str(), config, ctxt, &model, false);
            THEN("load should succeed") {
                REQUIRE(ret);
            }
        }
    }
}

SCENARIO("Export+Import geometry to/from 3mf file cycle", "[3mf]") {
    GIVEN("world vertices coordinates before save") {
        // load a model from stl file
        Model src_model;
        std::string src_file = std::string(TEST_DATA_DIR) + "/test_3mf/Prusa.stl";
        load_stl(src_file.c_str(), &src_model);
        src_model.add_default_instances();

        ModelObject* src_object = src_model.objects.front();

        // apply generic transformation to the 1st volume
        Geometry::Transformation src_volume_transform;
        src_volume_transform.set_offset({ 10.0, 20.0, 0.0 });
        src_volume_transform.set_rotation({ Geometry::deg2rad(25.0), Geometry::deg2rad(35.0), Geometry::deg2rad(45.0) });
        src_volume_transform.set_scaling_factor({ 1.1, 1.2, 1.3 });
        src_volume_transform.set_mirror({ -1.0, 1.0, -1.0 });
        src_object->volumes.front()->set_transformation(src_volume_transform);

        // apply generic transformation to the 1st instance
        Geometry::Transformation src_instance_transform;
        src_instance_transform.set_offset({ 5.0, 10.0, 0.0 });
        src_instance_transform.set_rotation({ Geometry::deg2rad(12.0), Geometry::deg2rad(13.0), Geometry::deg2rad(14.0) });
        src_instance_transform.set_scaling_factor({ 0.9, 0.8, 0.7 });
        src_instance_transform.set_mirror({ 1.0, -1.0, -1.0 });
        src_object->instances.front()->set_transformation(src_instance_transform);

        WHEN("model is saved+loaded to/from 3mf file") {
            // save the model to 3mf file
            std::string test_file = std::string(TEST_DATA_DIR) + "/test_3mf/prusa.3mf";
            store_3mf(test_file.c_str(), &src_model, nullptr, false);

            // load back the model from the 3mf file
            Model dst_model;
            DynamicPrintConfig dst_config;
            {
                ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Disable };
                load_3mf(test_file.c_str(), dst_config, ctxt, &dst_model, false);
            }
            boost::filesystem::remove(test_file);

            // compare meshes
            TriangleMesh src_mesh = src_model.mesh();
            TriangleMesh dst_mesh = dst_model.mesh();

            bool res = src_mesh.its.vertices.size() == dst_mesh.its.vertices.size();
            if (res) {
                for (size_t i = 0; i < dst_mesh.its.vertices.size(); ++i) {
                    res &= dst_mesh.its.vertices[i].isApprox(src_mesh.its.vertices[i]);
                }
            }
            THEN("world vertices coordinates after load match") {
                REQUIRE(res);
            }
        }
    }
}

SCENARIO("2D convex hull of sinking object", "[3mf]") {
    GIVEN("model") {
        // load a model
        Model model;
        std::string src_file = std::string(TEST_DATA_DIR) + "/test_3mf/Prusa.stl";
        load_stl(src_file.c_str(), &model);
        model.add_default_instances();

        WHEN("model is rotated, scaled and set as sinking") {
            ModelObject* object = model.objects.front();
            object->center_around_origin(false);

            // set instance's attitude so that it is rotated, scaled and sinking
            ModelInstance* instance = object->instances.front();
            instance->set_rotation(X, -M_PI / 4.0);
            instance->set_offset(Vec3d::Zero());
            instance->set_scaling_factor({ 2.0, 2.0, 2.0 });

            // calculate 2D convex hull
            Polygon hull_2d = object->convex_hull_2d(instance->get_transformation().get_matrix());

            // verify result
            // Unlike upstream PrusaSlicer, this fork's convex_hull_2d projects the
            // entire mesh: it does not clip a sinking object at the print bed, so the
            // hull extends to the full rotated extents of the model.
            Points result = {
                { -91501495, -15914144 },
                { 91501495, -15914144 },
                { 91501495, 13792823 },
                { 34846496, 14717717 },
                { -85501495, 13917981 },
                { -91501495, 13792823 }
            };

            // Allow 1um error due to floating point rounding.
            bool res = hull_2d.points.size() == result.size();
            if (res)
                for (size_t i = 0; i < result.size(); ++ i) {
                    const Point &p1 = result[i];
                    const Point &p2 = hull_2d.points[i];
                    if (std::abs(p1.x() - p2.x()) > 1 || std::abs(p1.y() - p2.y()) > 1) {
                        res = false;
                        break;
                    }
                }

            THEN("2D convex hull should match with reference") {
                for (const Point &p : hull_2d.points)
                    UNSCOPED_INFO("actual hull point: { " << p.x() << ", " << p.y() << " }");
                REQUIRE(res);
            }
        }
    }
}

SCENARIO("Mirrored instance transforms survive 3mf round trips", "[3mf][Regression]") {
    const bool bbs_format = GENERATE(false, true);

    GIVEN("an instance with a valid mirrored transform") {
        Model model;
        const std::string src_file = std::string(TEST_DATA_DIR) + "/test_3mf/Prusa.stl";
        REQUIRE(load_stl(src_file.c_str(), &model));
        model.add_default_instances();

        Transform3d mirrored = Transform3d::Identity();
        mirrored.linear() <<
             4.4408921e-16,  0.819152044,  0.573576436,
             1.0,           -4.4408921e-16, -1.11022302e-16,
            -5.55111512e-17, -0.573576436,  0.819152044;
        mirrored.translation() = Vec3d(700.41477, -169.930939, 63.392571);
        REQUIRE_THAT(mirrored.linear().determinant(), Catch::Matchers::WithinAbs(-1.0, 1e-8));
        model.objects.front()->instances.front()->set_transformation(Geometry::Transformation(mirrored));
        const TriangleMesh expected_mesh = model.mesh();

        WHEN("the model is stored and loaded") {
            // The bbs exporter writes scratch files through Model::get_backup_path(), which is
            // rooted at temporary_dir(). Headless tests must set that, or the path resolves to
            // the root of the current drive.
            const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
            boost::filesystem::create_directories(tmp_root);
            Slic3r::set_temporary_dir(tmp_root.string());
            const std::string test_file = (tmp_root / (bbs_format ? "mirrored_bbs.3mf" : "mirrored_std.3mf")).string();

            DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
            if (bbs_format) {
                StoreParams store_params;
                store_params.path     = test_file.c_str();
                store_params.model    = &model;
                store_params.config   = &config;
                store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
                REQUIRE(store_bbs_3mf(store_params));
            } else {
                REQUIRE(store_3mf(test_file.c_str(), &model, &config, false));
            }

            Model dst_model;
            DynamicPrintConfig dst_config;
            ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
            PlateDataPtrs dst_plates;
            std::vector<Preset*> project_presets;
            ScopeGuard cleanup([&dst_plates, &project_presets, &test_file]() {
                release_PlateData_list(dst_plates);
                for (Preset *preset : project_presets)
                    delete preset;
                boost::filesystem::remove(test_file);
            });
            if (bbs_format) {
                bool is_bbl_3mf = false;
                Semver file_version;
                REQUIRE(load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &dst_plates,
                                     &project_presets, &is_bbl_3mf, &file_version, nullptr,
                                     LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                                     LoadStrategy::Silence));
            } else {
                REQUIRE(load_3mf(test_file.c_str(), dst_config, ctxt, &dst_model, false));
            }

            THEN("the mirrored transform and world geometry are preserved") {
                REQUIRE(dst_model.objects.size() == 1);
                REQUIRE(dst_model.objects.front()->instances.size() == 1);
                const Transform3d &loaded = dst_model.objects.front()->instances.front()->get_matrix();
                REQUIRE(loaded.linear().determinant() < 0.0);

                const TriangleMesh loaded_mesh = dst_model.mesh();
                REQUIRE(loaded_mesh.its.vertices.size() == expected_mesh.its.vertices.size());
                for (size_t i = 0; i < loaded_mesh.its.vertices.size(); ++i)
                    REQUIRE(loaded_mesh.its.vertices[i].isApprox(expected_mesh.its.vertices[i], 1e-5f));
            }
        }
    }
}


// True if the loader would drop or rename this key on the way in: PrintConfigDef::handle_legacy()
// clears obsolete keys (extruder_type and silent_mode are in that set although print_config_def
// still defines them), and a round trip cannot expect those back.
static bool retired_on_load(const std::string &key)
{
    t_config_option_key legacy_key = key;
    std::string         value;
    PrintConfigDef::handle_legacy(legacy_key, value);
    return legacy_key != key;
}

// A headless project save. store_bbs_3mf serializes the whole project config with
// ConfigBase::save_to_json (_add_project_config_file_to_archive); a config built from the static
// defaults rather than from a PresetBundle used to crash there on its first coEnums member, whose
// keys map was never set. The application never hit it because its project config comes from a
// PresetBundle, but anything headless that stores a project did.
SCENARIO("A project built from the static default config survives a project 3MF round trip", "[3mf][Config]") {
    GIVEN("a one-part model and DynamicPrintConfig::full_print_config()") {
        Model src_model;
        ModelObject *src_object = src_model.add_object();
        src_object->name = "cube";
        src_object->add_volume(make_cube(10., 10., 10.))->name = "cube";
        src_object->add_instance();
        src_object->ensure_on_bed();
        DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();

        WHEN("the project is stored and loaded again") {
            // The exporter writes its scratch config through Model::get_backup_path(), which is rooted at
            // temporary_dir(). The application sets that at startup; a test that exercises the project
            // writer has to as well, or the path resolves to the root of the current drive.
            const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
            boost::filesystem::create_directories(tmp_root);
            Slic3r::set_temporary_dir(tmp_root.string());
            const std::string test_file = (tmp_root / "full_print_config_project.3mf").string();

            StoreParams store_params;
            store_params.path     = test_file.c_str();
            store_params.model    = &src_model;
            store_params.config   = &store_config;
            store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
            const bool stored = store_bbs_3mf(store_params);

            Model                     dst_model;
            DynamicPrintConfig        dst_config;
            ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
            PlateDataPtrs             plate_data;
            std::vector<Preset*>      project_presets;
            bool                      is_bbl_3mf = false;
            Semver                    file_version;
            const bool loaded = stored && load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model,
                                                       &plate_data, &project_presets, &is_bbl_3mf, &file_version,
                                                       nullptr,
                                                       LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                                                       LoadStrategy::AddDefaultInstances | LoadStrategy::Silence);
            release_PlateData_list(plate_data);
            boost::filesystem::remove(test_file);

            THEN("store and load both succeed") {
                REQUIRE(stored);
                REQUIRE(loaded);
            }

            THEN("the coEnums options come back by name, with the values they were stored with") {
                REQUIRE(loaded);
                for (const std::string &key : store_config.keys()) {
                    const ConfigOption *opt = store_config.option(key);
                    if (opt->type() != coEnums || retired_on_load(key))
                        continue;
                    INFO("option " << key);
                    REQUIRE(dst_config.has(key));
                    CHECK(*dst_config.option(key) == *opt);
                }
            }
        }
    }
}

// The prime tower angle set on the Process tab or with the Rotate tool is an ordinary print
// setting (Orca #15227): a project saves and reopens with it, next to the per-plate position.
TEST_CASE("A project 3MF keeps the prime tower rotation angle and position", "[3mf][Config][WipeTowerRotation]")
{
    Model src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name = "cube";
    src_object->add_volume(make_cube(10., 10., 10.))->name = "cube";
    src_object->add_instance();
    src_object->ensure_on_bed();
    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
    store_config.set_key_value("wipe_tower_rotation_angle", new ConfigOptionFloat(37.5));
    store_config.set_key_value("wipe_tower_x", new ConfigOptionFloats({ 120.25 }));
    store_config.set_key_value("wipe_tower_y", new ConfigOptionFloats({ 80.5 }));

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string test_file = (tmp_root / "wipe_tower_rotation_project.3mf").string();

    StoreParams store_params;
    store_params.path     = test_file.c_str();
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    const bool stored = store_bbs_3mf(store_params);

    Model                     dst_model;
    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset*>      project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool loaded = stored && load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets,
                                               &is_bbl_3mf, &file_version, nullptr,
                                               LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances |
                                                   LoadStrategy::Silence);
    release_PlateData_list(plate_data);
    boost::filesystem::remove(test_file);

    REQUIRE(stored);
    REQUIRE(loaded);
    REQUIRE(dst_config.has("wipe_tower_rotation_angle"));
    CHECK(dst_config.opt_float("wipe_tower_rotation_angle") == Approx(37.5));
    REQUIRE(dst_config.option<ConfigOptionFloats>("wipe_tower_x") != nullptr);
    CHECK(dst_config.option<ConfigOptionFloats>("wipe_tower_x")->get_at(0) == Approx(120.25));
    CHECK(dst_config.option<ConfigOptionFloats>("wipe_tower_y")->get_at(0) == Approx(80.5));
}

// A part's "matrix" in model_settings.config is written as the part's placement times its source transform
// (the placement baked into its mesh when it was imported). It was read back whole into the source transform,
// so each save and open multiplied the part's placement into it once more. The reader now takes the part's
// placement back out, and two round trips leave the source transform, and so the matrix written, as it was.
TEST_CASE("A part's source transform is the same after two project round trips", "[3mf][Regression]")
{
    Model src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name = "two parts";
    src_object->add_volume(make_cube(10., 10., 10.))->name = "base";
    ModelVolume *placed = src_object->add_volume(make_cube(4., 6., 8.));
    placed->name = "placed";
    placed->set_rotation(Vec3d(0., PI / 6., PI / 2.));
    placed->set_scaling_factor(Vec3d(1., 2., 1.));
    placed->set_offset(Vec3d(12., -5., 3.));
    // As an import that baked a placement into the part's mesh leaves it.
    Transform3d baked = Geometry::translation_transform(Vec3d(1., 2., 3.)) * Geometry::rotation_transform(Vec3d(PI / 4., 0., 0.));
    placed->source.transform = Geometry::Transformation(baked);
    src_object->add_instance();
    src_object->ensure_on_bed();

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();

    auto round_trip = [&](Model &src, Model &dst, const std::string &name) {
        const std::string test_file = (tmp_root / name).string();
        StoreParams store_params;
        store_params.path     = test_file.c_str();
        store_params.model    = &src;
        store_params.config   = &store_config;
        store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
        const bool stored = store_bbs_3mf(store_params);

        DynamicPrintConfig        dst_config;
        ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
        PlateDataPtrs             plate_data;
        std::vector<Preset*>      project_presets;
        bool                      is_bbl_3mf = false;
        Semver                    file_version;
        const bool loaded = stored && load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst, &plate_data, &project_presets,
                                                   &is_bbl_3mf, &file_version, nullptr,
                                                   LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                                                       LoadStrategy::AddDefaultInstances | LoadStrategy::Silence);
        release_PlateData_list(plate_data);
        boost::filesystem::remove(test_file);
        REQUIRE(stored);
        REQUIRE(loaded);
        REQUIRE(dst.objects.size() == 1);
        REQUIRE(dst.objects.front()->volumes.size() == 2);
    };

    Model once;
    round_trip(src_model, once, "part_matrix_once.3mf");
    Model twice;
    round_trip(once, twice, "part_matrix_twice.3mf");

    for (const Model *model : { &once, &twice }) {
        const ModelObject *object = model->objects.front();
        for (size_t i = 0; i < 2; ++i) {
            const ModelVolume *src = src_object->volumes[i];
            const ModelVolume *dst = object->volumes[i];
            CAPTURE(model == &once ? "once" : "twice", dst->name);
            CHECK(dst->name == src->name);
            INFO("source transform\n" << dst->source.transform.get_matrix().matrix() << "\nexpected\n"
                                      << src->source.transform.get_matrix().matrix());
            CHECK(dst->source.transform.get_matrix().isApprox(src->source.transform.get_matrix(), 1e-5));
            INFO("placement\n" << dst->get_matrix().matrix() << "\nexpected\n" << src->get_matrix().matrix());
            CHECK(dst->get_matrix().isApprox(src->get_matrix(), 1e-5));
        }
    }
}

// A project or sliced-plate file whose name holds Chinese and accented characters (the default export
// name is the project name). The exporter writes "<name>.tmp" and renames it into place; with
// boost::filesystem narrow paths on Windows converted by the ANSI code page, that step failed and the
// file vanished without a message. The path is UTF-8, as the application passes it.
TEST_CASE("A project 3MF can be stored under a non-ASCII file name", "[3mf][Regression][Utf8Path]")
{
    Model src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name = "cube";
    src_object->add_volume(make_cube(10., 10., 10.))->name = "cube";
    src_object->add_instance();
    src_object->ensure_on_bed();
    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    // boost::filesystem paths are UTF-8 here: libslic3r_tests.cpp imbues them once at the start of the
    // run, as the application does at startup. Never imbue mid-run (see TemporaryDirListener).
    const std::string leaf     = u8"\u6CE3\u8840_\u00E9_test.3mf";
    const std::string tmp_leaf = leaf + ".tmp";
    const std::string test_dir = tmp_root.string();
    const std::string test_file = test_dir + "/" + leaf;
    boost::system::error_code ec;
    boost::filesystem::remove(test_file, ec);

    StoreParams store_params;
    store_params.path     = test_file;
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    const bool stored = store_bbs_3mf(store_params);
    INFO(store_params.error);
    REQUIRE(stored);
    CHECK(store_params.error.empty());
    CHECK(boost::filesystem::exists(test_file, ec));
    CHECK_FALSE(boost::filesystem::exists(test_dir + "/" + tmp_leaf, ec));

    Model                     dst_model;
    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset*>      project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool loaded = load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets,
                                     &is_bbl_3mf, &file_version, nullptr,
                                     LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances |
                                         LoadStrategy::Silence);
    release_PlateData_list(plate_data);
    boost::filesystem::remove(test_file, ec);
    REQUIRE(loaded);
    CHECK(dst_model.objects.size() == 1);
}

// The reported failure: an auxiliary picture (Model Pictures / Profile Pictures) with a Chinese file
// name, as WeChat names its images, made the whole export fail because the exporter handed the file to
// miniz through the ANSI code page.
TEST_CASE("A project 3MF packs and restores an auxiliary file with a non-ASCII name", "[3mf][Regression][Utf8Path]")
{
    Model src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name = "cube";
    src_object->add_volume(make_cube(10., 10., 10.))->name = "cube";
    src_object->add_instance();
    src_object->ensure_on_bed();
    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());

    const std::string pic_leaf = u8"\u5FAE\u4FE1\u56FE\u7247_20261023_3.webp";
    const std::string pic_dir  = src_model.get_auxiliary_file_temp_path() + "/Model Pictures";
    boost::filesystem::create_directories(pic_dir);
    const std::string pic_file = pic_dir + "/" + pic_leaf;
    {
        boost::nowide::ofstream out(pic_file, std::ios::binary);
        out << "not really a webp, but bytes";
    }
    REQUIRE(boost::filesystem::exists(pic_file));

    const std::string test_file = (tmp_root / "aux_utf8_project.3mf").string();
    StoreParams store_params;
    store_params.path     = test_file;
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence;
    const bool stored = store_bbs_3mf(store_params);
    INFO(store_params.error);
    REQUIRE(stored);

    Model                     dst_model;
    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset*>      project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool loaded = load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets,
                                     &is_bbl_3mf, &file_version, nullptr,
                                     LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::LoadAuxiliary |
                                         LoadStrategy::AddDefaultInstances | LoadStrategy::Silence);
    release_PlateData_list(plate_data);
    REQUIRE(loaded);
    const std::string restored = dst_model.get_auxiliary_file_temp_path() + "/Model Pictures/" + pic_leaf;
    CHECK(boost::filesystem::exists(restored));
    boost::system::error_code ec;
    boost::filesystem::remove(test_file, ec);
}

// A destination that cannot be written reports why instead of failing silently.
TEST_CASE("A failed 3MF store reports the exporter's error text", "[3mf][Regression][Utf8Path]")
{
    Model src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name = "cube";
    src_object->add_volume(make_cube(10., 10., 10.))->name = "cube";
    src_object->add_instance();
    src_object->ensure_on_bed();
    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());

    StoreParams store_params;
    store_params.path     = (tmp_root / "no_such_folder_utf8" / "x.3mf").string();
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    CHECK_FALSE(store_bbs_3mf(store_params));
    CHECK_FALSE(store_params.error.empty());
}

// Orca #16503: the exclude-object outline tolerance is an ordinary print setting, saved with the project.
TEST_CASE("A project 3MF keeps the exclude object outline tolerance", "[3mf][Config][ExcludeObject]")
{
    Model src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name = "cube";
    src_object->add_volume(make_cube(10., 10., 10.))->name = "cube";
    src_object->add_instance();
    src_object->ensure_on_bed();
    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
    store_config.set_key_value("exclude_object_tolerance", new ConfigOptionFloat(0.2));

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string test_file = (tmp_root / "exclude_object_tolerance_project.3mf").string();

    StoreParams store_params;
    store_params.path     = test_file.c_str();
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    const bool stored = store_bbs_3mf(store_params);

    Model                     dst_model;
    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset*>      project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool loaded = stored && load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets,
                                               &is_bbl_3mf, &file_version, nullptr,
                                               LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances |
                                                   LoadStrategy::Silence);
    release_PlateData_list(plate_data);
    boost::filesystem::remove(test_file);

    REQUIRE(stored);
    REQUIRE(loaded);
    REQUIRE(dst_config.has("exclude_object_tolerance"));
    CHECK(dst_config.opt_float("exclude_object_tolerance") == Approx(0.2));
}

// ---------------------------------------------------------------------------------------------
// Ultra (support groups) - Stage 2 / T5: per-part support data through a project 3MF.
//
// The project format is bbs_3mf, NOT the legacy writer the scenarios above use: store_3mf()
// emits a plain PrusaSlicer 3MF and never writes a volume's ModelConfig, so a round trip through
// it could not say anything about group data. store_bbs_3mf()/load_bbs_3mf() is the pair the
// application uses when the user saves a project and opens it again.
//
// Two things an earlier attempt tripped over, fixed here rather than worked around:
//   * StoreParams::config is dereferenced unconditionally (_add_model_config_file_to_archive
//     takes a const DynamicPrintConfig&), so it has to be a real config and not nullptr;
//   * without SaveStrategy::Silence the exporter writes an origin.txt under the model's backup
//     path, which a bare Model has not got.
//
// docs/superpowers/plans/2026-09-02-support-sets-and-groups.md, Stage 2 "Gate" item 1.
// ---------------------------------------------------------------------------------------------
SCENARIO("Support group data survives a project 3MF round trip", "[3mf][SupportGroups]") {
    GIVEN("a two-part object whose parts carry a support group and part-level support values") {
        // A pillar with a plate floating above it: an overhang, so the corpus case built from
        // this same fixture really does generate support.
        Model src_model;
        ModelObject* src_object = src_model.add_object();
        src_object->name = "two_part_groups";
        src_object->add_volume(make_cube(10., 10., 20.))->name = "pillar";
        src_object->add_volume(make_cube(30., 10.,  2.))->name = "plate";
        src_object->volumes[1]->set_offset({ -10., 0., 20. });
        src_object->add_instance();
        src_object->ensure_on_bed();

        // Part A stays in the default group but carries one override, part B is group "B" with
        // the four values a support set writes. Both tiers are represented: A keys
        // (interface geometry and filament) and a B key (support_top_z_distance).
        ModelVolume* a = src_object->volumes[0];
        ModelVolume* b = src_object->volumes[1];
        a->config.set_key_value("support_interface_bottom_layers", new ConfigOptionInt(1));
        b->config.set_key_value("support_group",                new ConfigOptionString("B"));
        b->config.set_key_value("support_interface_top_layers",  new ConfigOptionInt(5));
        b->config.set_key_value("support_interface_spacing",     new ConfigOptionFloat(0.15));
        b->config.set_key_value("support_interface_filament",    new ConfigOptionInt(2));
        b->config.set_key_value("support_top_z_distance",        new ConfigOptionFloat(0.));

        WHEN("the project is stored and loaded again") {
            const std::string test_file = std::string(TEST_DATA_DIR) + "/test_3mf/support_groups.3mf";
            DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();

            // The exporter writes its scratch config through Model::get_backup_path(), which is
            // rooted at temporary_dir(). The application sets that at startup; a test that
            // exercises the project writer has to as well, or the path resolves to the root of
            // the current drive.
            const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
            boost::filesystem::create_directories(tmp_root);
            Slic3r::set_temporary_dir(tmp_root.string());

            // A libslic3r bug this test must not trip over, and worth recording:
            // ConfigOptionEnumsGenericTempl::set() copies only the values, never keys_map, so a
            // coEnums member of a STATIC config class - FullPrintConfig, i.e. what
            // full_print_config() is built from - keeps keys_map == nullptr, and
            // serialize_single_value() dereferences it with no check. The exporter serialises the
            // whole config to JSON (_add_project_config_file_to_archive), so it crashes there. A
            // project config that came from a PresetBundle has the maps, which is why the
            // application never hits this.
            // Rebuild those options straight from print_config_def instead: DynamicConfig's
            // create path clones the def's default value, and THAT clone carries keys_map.
            // Erasing them is not enough - a project config with no nozzle_volume_type crashes
            // the CLI on load.
            for (const std::string& key : store_config.keys())
                if (const ConfigOption* opt = store_config.option(key); opt != nullptr && opt->type() == coEnums) {
                    store_config.erase(key);
                    store_config.option(key, true);
                }

            StoreParams store_params;
            store_params.path     = test_file.c_str();
            store_params.model    = &src_model;
            store_params.config   = &store_config;
            store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
            const bool stored = store_bbs_3mf(store_params);

            Model                 dst_model;
            DynamicPrintConfig    dst_config;
            ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
            PlateDataPtrs         plate_data;
            std::vector<Preset*>  project_presets;
            bool                  is_bbl_3mf = false;
            Semver                file_version;
            const bool loaded = stored && load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model,
                                                       &plate_data, &project_presets, &is_bbl_3mf, &file_version,
                                                       nullptr,
                                                       LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                                                       LoadStrategy::AddDefaultInstances | LoadStrategy::Silence);
            release_PlateData_list(plate_data);
            boost::filesystem::remove(test_file);

            THEN("store and load both succeed") {
                REQUIRE(stored);
                REQUIRE(loaded);
            }

            THEN("both volumes come back with byte-identical configs") {
                REQUIRE(dst_model.objects.size() == 1);
                REQUIRE(dst_model.objects.front()->volumes.size() == src_object->volumes.size());
                for (size_t i = 0; i < src_object->volumes.size(); ++ i) {
                    const DynamicPrintConfig& want = src_object->volumes[i]->config.get();
                    const DynamicPrintConfig& have = dst_model.objects.front()->volumes[i]->config.get();
                    INFO("volume " << i);
                    REQUIRE(have.keys() == want.keys());
                    for (const std::string& key : want.keys()) {
                        INFO("key " << key);
                        REQUIRE(*have.option(key) == *want.option(key));
                    }
                }
            }

            THEN("support_group and the tier values are intact, and nothing leaked onto part A") {
                REQUIRE(dst_model.objects.size() == 1);
                const ModelObject* dst_object = dst_model.objects.front();
                REQUIRE(dst_object->volumes.size() == 2);
                const DynamicPrintConfig& da = dst_object->volumes[0]->config.get();
                const DynamicPrintConfig& db = dst_object->volumes[1]->config.get();

                REQUIRE(! da.has("support_group"));
                REQUIRE(da.opt_int("support_interface_bottom_layers") == 1);

                REQUIRE(db.has("support_group"));
                REQUIRE(db.opt_string("support_group") == "B");
                REQUIRE(db.opt_int("support_interface_top_layers") == 5);
                REQUIRE(db.opt_float("support_interface_spacing") == Approx(0.15));
                REQUIRE(db.opt_int("support_interface_filament") == 2);
                REQUIRE(db.opt_float("support_top_z_distance") == Approx(0.));
            }

            THEN("the geometry is unchanged") {
                // The other half of the stock-Orca degradation claim: dropping the key costs the
                // reader nothing but the key.
                REQUIRE(dst_model.mesh().its.vertices.size() == src_model.mesh().its.vertices.size());
                REQUIRE(dst_model.mesh().its.indices.size() == src_model.mesh().its.indices.size());
            }
        }
    }
}

// Modifier support groups (tests/design_modifier_support_groups.md section 6, PR 4): a plain
// modifier carrying a support_group label is saved like any other volume config - no new keys -
// and must come back a labelled MODIFIER, not a part, with every value intact.
SCENARIO("A labelled modifier's support group survives a project 3MF round trip", "[3mf][SupportGroups]") {
    GIVEN("a two-part object with a box modifier in group \"PETG\" under the plate") {
        Model src_model;
        ModelObject* src_object = src_model.add_object();
        src_object->name = "modifier_group";
        src_object->add_volume(make_cube(10., 10., 20.))->name = "pillar";
        src_object->add_volume(make_cube(30., 10.,  2.))->name = "plate";
        src_object->volumes[1]->set_offset({ -10., 0., 20. });
        ModelVolume* m = src_object->add_volume(make_cube(12., 12., 4.));
        m->name = "petg_box";
        m->set_type(ModelVolumeType::PARAMETER_MODIFIER);
        m->set_offset({ 5., -1., 18. });
        m->config.set_key_value("support_group",                new ConfigOptionString("PETG"));
        m->config.set_key_value("support_interface_filament",    new ConfigOptionInt(2));
        m->config.set_key_value("support_interface_top_layers",  new ConfigOptionInt(3));
        m->config.set_key_value("support_interface_spacing",     new ConfigOptionFloat(0.));
        // An unlabelled modifier with a stray support key: stays inert (D8) and must stay unlabelled.
        ModelVolume* plain = src_object->add_volume(make_cube(4., 4., 4.));
        plain->name = "plain_modifier";
        plain->set_type(ModelVolumeType::PARAMETER_MODIFIER);
        plain->config.set_key_value("support_interface_top_layers", new ConfigOptionInt(4));
        src_object->add_instance();
        src_object->ensure_on_bed();

        WHEN("the project is stored and loaded again") {
            const std::string test_file = std::string(TEST_DATA_DIR) + "/test_3mf/support_groups_modifier.3mf";
            DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
            const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
            boost::filesystem::create_directories(tmp_root);
            Slic3r::set_temporary_dir(tmp_root.string());
            // Same coEnums keys_map workaround as the scenario above.
            for (const std::string& key : store_config.keys())
                if (const ConfigOption* opt = store_config.option(key); opt != nullptr && opt->type() == coEnums) {
                    store_config.erase(key);
                    store_config.option(key, true);
                }

            StoreParams store_params;
            store_params.path     = test_file.c_str();
            store_params.model    = &src_model;
            store_params.config   = &store_config;
            store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
            const bool stored = store_bbs_3mf(store_params);

            Model                 dst_model;
            DynamicPrintConfig    dst_config;
            ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
            PlateDataPtrs         plate_data;
            std::vector<Preset*>  project_presets;
            bool                  is_bbl_3mf = false;
            Semver                file_version;
            const bool loaded = stored && load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model,
                                                       &plate_data, &project_presets, &is_bbl_3mf, &file_version,
                                                       nullptr,
                                                       LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                                                       LoadStrategy::AddDefaultInstances | LoadStrategy::Silence);
            release_PlateData_list(plate_data);
            boost::filesystem::remove(test_file);

            THEN("the modifiers come back as modifiers, with their configs byte-identical") {
                REQUIRE(stored);
                REQUIRE(loaded);
                REQUIRE(dst_model.objects.size() == 1);
                const ModelObject* dst_object = dst_model.objects.front();
                REQUIRE(dst_object->volumes.size() == 4);
                std::map<std::string, const ModelVolume*> by_name;
                for (const ModelVolume* v : dst_object->volumes)
                    by_name[v->name] = v;
                for (const ModelVolume* want : src_object->volumes) {
                    INFO("volume " << want->name);
                    REQUIRE(by_name.count(want->name) == 1);
                    const ModelVolume* have = by_name[want->name];
                    REQUIRE(have->type() == want->type());
                    REQUIRE(have->config.get().keys() == want->config.get().keys());
                    for (const std::string& key : want->config.get().keys()) {
                        INFO("key " << key);
                        REQUIRE(*have->config.get().option(key) == *want->config.get().option(key));
                    }
                }
                const ModelVolume* petg = by_name["petg_box"];
                REQUIRE(petg->is_modifier());
                REQUIRE(petg->config.get().opt_string("support_group") == "PETG");
                REQUIRE(PrintObject::volume_carries_support_group(*petg));
                REQUIRE_FALSE(PrintObject::volume_carries_support_group(*by_name["plain_modifier"]));
                // The resolver sees one modifier group with its own interface filament.
                const std::vector<unsigned int> extruders = PrintObject::support_group_interface_extruders(*dst_object, 0);
                REQUIRE(extruders == std::vector<unsigned int>{ 1u });
            }
        }
    }
}

// A build that does not know support_group - stock Orca or Bambu Studio - drops it silently on
// load rather than throwing UnknownOptionException: PrintConfigDef::handle_legacy() clears an
// opt_key it does not recognise and returns, and ConfigBase::set_deserialize() then skips it.
// This is the mechanism behind "a project with groups still opens everywhere", asserted here
// against a key this build genuinely does not have. No stock build was run.
SCENARIO("An unknown support key degrades gracefully the way stock Orca would", "[3mf][SupportGroups]") {
    GIVEN("a key this build does not define") {
        t_config_option_key key   = "support_group_from_a_newer_build";
        std::string         value = "B";
        WHEN("handle_legacy sees it") {
            PrintConfigDef::handle_legacy(key, value);
            THEN("the key is cleared, which is how the loader drops it without failing") {
                REQUIRE(key.empty());
            }
        }
    }
    GIVEN("support_group itself, which THIS build does define") {
        t_config_option_key key   = "support_group";
        std::string         value = "B";
        WHEN("handle_legacy sees it") {
            PrintConfigDef::handle_legacy(key, value);
            THEN("it survives untouched") {
                REQUIRE(key == "support_group");
                REQUIRE(value == "B");
                REQUIRE(print_config_def.has("support_group"));
            }
        }
    }
}

// The sliced-plate half of Metadata/slice_info.config. A Bambu H2C rejects a plate 3MF that
// carries only the pre-2.x schema (HMS 05004046), because on that machine the extruder alone does
// not identify a hotend: extruder 2 holds up to six nozzles. The schema that resolves it is the
// per-<filament> group_id / nozzle_diameter / volume_type and the <nozzle> table, plus
// nozzle_volume_type written as one value PER EXTRUDER rather than a single scalar.
// This asserts the writer and the importer agree on all of that, over a real store/load cycle.
// No printer was involved; this proves the file's shape, not the firmware's acceptance.
SCENARIO("A sliced plate carries the multi-nozzle slice_info schema through a 3MF round trip", "[3mf][H2C]") {
    GIVEN("a plate sliced on a two-extruder machine with each filament on its own nozzle") {
        Model src_model;
        ModelObject* src_object = src_model.add_object();
        src_object->name = "h2c_cube";
        src_object->add_volume(make_cube(10., 10., 10.))->name = "cube";
        src_object->add_instance();
        src_object->ensure_on_bed();

        DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
        // Same libslic3r quirk the support-group case documents above: a coEnums option that came
        // from a STATIC config class has no keys_map, and the project writer serialises it.
        for (const std::string& key : store_config.keys())
            if (const ConfigOption* opt = store_config.option(key); opt != nullptr && opt->type() == coEnums) {
                store_config.erase(key);
                store_config.option(key, true);
            }
        store_config.set_key_value("nozzle_diameter", new ConfigOptionFloats({ 0.4, 0.4 }));
        store_config.set_key_value("filament_colour", new ConfigOptionStrings({ "#000000", "#FFFFFF" }));
        store_config.set_key_value("filament_map",    new ConfigOptionInts({ 1, 2 }));
        store_config.option<ConfigOptionEnumsGeneric>("extruder_type", true)->values       = { 0, 0 };
        store_config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true)->values  = { 0, 0 };

        // Two logical nozzles, one per extruder; filament 0 on nozzle 0, filament 1 on nozzle 1.
        std::vector<MultiNozzleUtils::NozzleInfo> nozzle_list(2);
        nozzle_list[0].diameter = "0.4"; nozzle_list[0].volume_type = nvtStandard; nozzle_list[0].extruder_id = 0; nozzle_list[0].group_id = 0;
        nozzle_list[1].diameter = "0.4"; nozzle_list[1].volume_type = nvtStandard; nozzle_list[1].extruder_id = 1; nozzle_list[1].group_id = 1;
        auto group_result = MultiNozzleUtils::LayeredNozzleGroupResult::create({ 0, 1 }, nozzle_list, { 0u, 1u });
        REQUIRE(group_result);

        PlateData* plate = new PlateData();
        plate->plate_index      = 0;
        plate->is_sliced_valid  = true;
        plate->printer_model_id = "O1C2";
        plate->nozzle_diameters = "0.4,0.4";
        plate->gcode_prediction = "1000";
        plate->gcode_weight     = "12.34";
        plate->first_layer_time = "42";
        plate->filament_maps    = { 1, 2 };
        plate->nozzle_group_result = *group_result;
        plate->objects_and_instances.emplace_back(0, 0);
        for (int fid = 0; fid < 2; ++ fid) {
            FilamentInfo info;
            info.id                 = fid;
            info.type               = "PLA";
            info.color              = fid == 0 ? "#000000" : "#FFFFFF";
            info.filament_id        = fid == 0 ? "GFA00" : "GFA01";
            info.used_m             = 1.5f + fid;
            info.used_g             = 4.5f + fid;
            info.group_id           = { fid };
            info.nozzle_diameter    = 0.4;
            info.nozzle_volume_type = get_nozzle_volume_type_string(nvtStandard);
            info.used_for_object    = fid == 0;
            info.used_for_support   = fid == 1;
            plate->slice_filaments_info.push_back(info);
        }

        WHEN("the plate is stored into a 3MF and read back") {
            const std::string test_file = std::string(TEST_DATA_DIR) + "/test_3mf/h2c_slice_info.3mf";
            const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
            boost::filesystem::create_directories(tmp_root);
            Slic3r::set_temporary_dir(tmp_root.string());

            StoreParams store_params;
            store_params.path            = test_file.c_str();
            store_params.model           = &src_model;
            store_params.config          = &store_config;
            store_params.plate_data_list = { plate };
            store_params.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
            const bool stored = store_bbs_3mf(store_params);

            Model                     dst_model;
            DynamicPrintConfig        dst_config;
            ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
            PlateDataPtrs             plate_data;
            std::vector<Preset*>      project_presets;
            bool                      is_bbl_3mf = false;
            Semver                    file_version;
            const bool loaded = stored && load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model,
                                                       &plate_data, &project_presets, &is_bbl_3mf, &file_version,
                                                       nullptr,
                                                       LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                                                       LoadStrategy::AddDefaultInstances | LoadStrategy::Silence);

            THEN("store and load both succeed and one plate comes back") {
                REQUIRE(stored);
                REQUIRE(loaded);
                REQUIRE(plate_data.size() == 1);
            }

            THEN("nozzle_volume_type is a per-extruder list, not the old single scalar") {
                REQUIRE(plate_data.size() == 1);
                // Two extruders, so two values. The old writer emitted "0".
                REQUIRE(plate_data.front()->nozzle_volume_types == "0 0");
            }

            THEN("the <nozzle> table survives, so a filament's group_id resolves to a hotend") {
                REQUIRE(plate_data.size() == 1);
                const auto& nozzles = plate_data.front()->nozzles_info;
                REQUIRE(nozzles.size() == 2);
                REQUIRE(nozzles[0].group_id == 0);
                REQUIRE(nozzles[0].extruder_id == 0);
                REQUIRE(nozzles[0].diameter == "0.4");
                REQUIRE(nozzles[0].volume_type == nvtStandard);
                REQUIRE(nozzles[1].group_id == 1);
                REQUIRE(nozzles[1].extruder_id == 1);
            }

            THEN("every per-filament multi-nozzle attribute round trips") {
                REQUIRE(plate_data.size() == 1);
                const auto& filaments = plate_data.front()->slice_filaments_info;
                REQUIRE(filaments.size() == 2);
                for (size_t i = 0; i < filaments.size(); ++ i) {
                    INFO("filament " << i);
                    REQUIRE(filaments[i].id == int(i));
                    REQUIRE(filaments[i].group_id == std::vector<int>{ int(i) });
                    REQUIRE(filaments[i].nozzle_diameter == Approx(0.4));
                    REQUIRE(filaments[i].nozzle_volume_type == get_nozzle_volume_type_string(nvtStandard));
                }
                REQUIRE(filaments[0].used_for_object);
                REQUIRE(!filaments[0].used_for_support);
                REQUIRE(!filaments[1].used_for_object);
                REQUIRE(filaments[1].used_for_support);
            }

            THEN("the plate keeps the values the printer keys off") {
                REQUIRE(plate_data.size() == 1);
                REQUIRE(plate_data.front()->printer_model_id == "O1C2");
                REQUIRE(plate_data.front()->nozzle_diameters == "0.4,0.4");
                REQUIRE(plate_data.front()->first_layer_time == "42");
            }

            release_PlateData_list(plate_data);
            boost::filesystem::remove(test_file);
        }
        delete plate;
    }
}

// Owner report 2026-11-05: an H2C plate printed with the right rack's 0.8 and 0.6 showed "Nozzle Diameter: 0.4 | 0.4" in Bambu
// Connect, because slice_info's nozzle_diameters was the printer preset's nozzle_diameter. Bambu Studio writes one value per
// extruder, the size that extruder prints with; on a rack that is the nozzle the plate uses.
namespace {
std::optional<MultiNozzleUtils::LayeredNozzleGroupResult> rack_group(const std::vector<int> &filament_nozzle,
                                                                     const std::vector<std::pair<int, const char *>> &nozzles)
{
    std::vector<MultiNozzleUtils::NozzleInfo> list(nozzles.size());
    for (size_t i = 0; i < nozzles.size(); ++i) {
        list[i].extruder_id = nozzles[i].first;
        list[i].diameter    = nozzles[i].second;
        list[i].volume_type = nvtStandard;
        list[i].group_id    = int(i);
    }
    std::vector<unsigned int> used;
    for (size_t f = 0; f < filament_nozzle.size(); ++f)
        used.push_back(unsigned(f));
    return MultiNozzleUtils::LayeredNozzleGroupResult::create(filament_nozzle, list, used);
}
} // namespace

TEST_CASE("slice_info nozzle_diameters: per extruder, the size the plate prints with", "[3mf][H2C][NozzleDiameters]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats({ 0.4, 0.4 }));

    PlateData plate;
    plate.nozzle_diameters = "0.4,0.4";
    // No grouping (an unsliced plate): the extruders' own sizes.
    CHECK(slice_info_nozzle_diameters(plate, &config) == "0.4,0.4");
    // The project's sizes (P7) win over the printer preset's.
    plate.nozzle_diameters = "0.4,0.8";
    CHECK(slice_info_nozzle_diameters(plate, &config) == "0.4,0.8");
    plate.nozzle_diameters.clear();
    config.set_key_value("nozzle_diameter_override", new ConfigOptionFloats({ 0., 0.6 }));
    CHECK(slice_info_nozzle_diameters(plate, &config) == "0.4,0.6");
    config.set_key_value("nozzle_diameter_override", new ConfigOptionFloats({ 0. }));

    // The owner's plate: two cubes on the right rack's 0.8 and 0.6, the left unused, the right's mounted 0.4 unused.
    plate.nozzle_diameters    = "0.4,0.4";
    plate.nozzle_group_result = rack_group({ 1, 2 }, { { 0, "0.4" }, { 1, "0.8" }, { 1, "0.6" } });
    REQUIRE(plate.nozzle_group_result);
    CHECK(slice_info_nozzle_diameters(plate, &config) == "0.4,0.8");
    // tests/h2c_mixedslice.gcode.3mf prints the 0.6 first (nozzle_sequence [5,6]): the extruder's first nozzle in print order.
    plate.nozzle_change_sequence = { 2, 1 };
    CHECK(slice_info_nozzle_diameters(plate, &config) == "0.4,0.6");
    plate.nozzle_change_sequence.clear();
    // Left 0.4 for one cube, right rack 0.6 for the other.
    plate.nozzle_group_result = rack_group({ 0, 2 }, { { 0, "0.4" }, { 1, "0.4" }, { 1, "0.6" } });
    CHECK(slice_info_nozzle_diameters(plate, &config) == "0.4,0.6");
    // The right prints with its own 0.4 too: that is its size.
    plate.nozzle_group_result = rack_group({ 1, 2 }, { { 0, "0.4" }, { 1, "0.4" }, { 1, "0.6" } });
    CHECK(slice_info_nozzle_diameters(plate, &config) == "0.4,0.4");
}

SCENARIO("A rack plate's nozzle_diameters survive a 3MF round trip", "[3mf][H2C][NozzleDiameters]")
{
    Model        src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name        = "h2c_rack_cube";
    src_object->add_volume(make_cube(10., 10., 10.))->name = "cube";
    src_object->add_instance();
    src_object->ensure_on_bed();

    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
    for (const std::string &key : store_config.keys())
        if (const ConfigOption *opt = store_config.option(key); opt != nullptr && opt->type() == coEnums) {
            store_config.erase(key);
            store_config.option(key, true);
        }
    store_config.set_key_value("nozzle_diameter", new ConfigOptionFloats({ 0.4, 0.4 }));
    store_config.set_key_value("filament_colour", new ConfigOptionStrings({ "#000000", "#FFFFFF" }));
    store_config.set_key_value("filament_map", new ConfigOptionInts({ 2, 2 }));
    store_config.option<ConfigOptionEnumsGeneric>("extruder_type", true)->values      = { 0, 0 };
    store_config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true)->values = { 0, 0 };

    PlateData *plate           = new PlateData();
    plate->plate_index         = 0;
    plate->is_sliced_valid     = true;
    plate->printer_model_id    = "O1C2";
    plate->nozzle_diameters    = "0.4,0.4";
    plate->gcode_prediction    = "1000";
    plate->gcode_weight        = "12.34";
    plate->first_layer_time    = "42";
    plate->filament_maps       = { 2, 2 };
    plate->nozzle_group_result = rack_group({ 1, 2 }, { { 0, "0.4" }, { 1, "0.8" }, { 1, "0.6" } });
    REQUIRE(plate->nozzle_group_result);
    plate->objects_and_instances.emplace_back(0, 0);
    for (int fid = 0; fid < 2; ++fid) {
        FilamentInfo info;
        info.id                 = fid;
        info.type               = "PLA";
        info.color              = fid == 0 ? "#000000" : "#FFFFFF";
        info.filament_id        = "GFA00";
        info.used_m             = 1.5f;
        info.used_g             = 4.5f;
        info.group_id           = { fid + 1 };
        info.nozzle_diameter    = fid == 0 ? 0.8 : 0.6;
        info.nozzle_volume_type = get_nozzle_volume_type_string(nvtStandard);
        info.used_for_object    = true;
        plate->slice_filaments_info.push_back(info);
    }

    const std::string test_file = std::string(TEST_DATA_DIR) + "/test_3mf/h2c_rack_nozzle_diameters.3mf";
    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());

    StoreParams store_params;
    store_params.path            = test_file.c_str();
    store_params.model           = &src_model;
    store_params.config          = &store_config;
    store_params.plate_data_list = { plate };
    store_params.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(store_params));

    Model                     dst_model;
    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    REQUIRE(load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets, &is_bbl_3mf, &file_version, nullptr,
                         LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence));
    REQUIRE(plate_data.size() == 1);
    // The right extruder prints with its rack's 0.8 first: "0.4,0.8", not the preset's "0.4,0.4".
    CHECK(plate_data.front()->nozzle_diameters == "0.4,0.8");
    // The per-filament sizes carry the rest.
    REQUIRE(plate_data.front()->slice_filaments_info.size() == 2);
    CHECK(plate_data.front()->slice_filaments_info[0].nozzle_diameter == Approx(0.8));
    CHECK(plate_data.front()->slice_filaments_info[1].nozzle_diameter == Approx(0.6));
    // The project settings keep the printer preset's nozzle_diameter (the project's sizes are its override key).
    const auto *nd = dst_config.option<ConfigOptionFloats>("nozzle_diameter");
    REQUIRE(nd != nullptr);
    CHECK(nd->values == std::vector<double>{ 0.4, 0.4 });

    release_PlateData_list(plate_data);
    boost::filesystem::remove(test_file);
    delete plate;
}

// Deft: Metadata/model_settings.config's <object> block order came from a direct range-for over
// _BBS_3MF_Exporter::ObjectToObjectDataMap, a std::map<ModelObject const*, ObjectData> - so the
// order was the heap-pointer order of the ModelObjects, which two exports of an equivalent model
// need not agree on (ASLR, allocator layout, whatever ran before in the process). Everything else
// about the file - every byte inside one <object> block - was already deterministic; only the
// relative order of the blocks moved. The fix walks a vector sorted by ObjectData::object_id (the
// id= attribute, assigned in model.objects order by a per-export counter, not a global one) instead
// of the map directly. This builds two independently-allocated Model instances with several
// objects each, so their ModelObjects do not share addresses, exports each, and requires the raw
// Metadata/model_settings.config bytes to match byte for byte.
static std::string extract_zip_entry(const std::string& zip_path, const std::string& entry_name)
{
    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    if (!open_zip_reader(&archive, zip_path))
        return {};
    size_t size = 0;
    void*  data = mz_zip_reader_extract_file_to_heap(&archive, entry_name.c_str(), &size, 0);
    std::string result;
    if (data != nullptr) {
        result.assign(static_cast<const char*>(data), size);
        mz_free(data);
    }
    close_zip_reader(&archive);
    return result;
}

static void build_multi_object_model(Model& model)
{
    // Distinct names/sizes/volume counts per object, several objects, so a pointer-order
    // permutation would be visible: each object's serialized block differs from the others'.
    struct Spec { const char* name; double a, b, c; int extra_volumes; };
    static const Spec specs[] = {
        { "alpha",   10., 10., 10., 0 },
        { "bravo",   12.,  8., 14., 1 },
        { "charlie",  6., 20.,  9., 0 },
        { "delta",   15., 15.,  5., 2 },
    };
    for (const Spec& s : specs) {
        ModelObject* obj = model.add_object();
        obj->name = s.name;
        obj->add_volume(make_cube(s.a, s.b, s.c))->name = std::string(s.name) + "_body";
        for (int i = 0; i < s.extra_volumes; ++i)
            obj->add_volume(make_cube(2., 2., 2.))->name = std::string(s.name) + "_extra";
        obj->add_instance();
        obj->ensure_on_bed();
    }
}

SCENARIO("model_settings.config's object order does not depend on where the Model was allocated", "[3mf][Determinism]") {
    GIVEN("two independently-built models with the same objects in the same order") {
        const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
        boost::filesystem::create_directories(tmp_root);
        Slic3r::set_temporary_dir(tmp_root.string());

        DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
        for (const std::string& key : store_config.keys())
            if (const ConfigOption* opt = store_config.option(key); opt != nullptr && opt->type() == coEnums) {
                store_config.erase(key);
                store_config.option(key, true);
            }

        WHEN("the model is exported to a fresh 3MF several times, each from its own Model instance") {
            const int kRuns = 5;
            std::vector<std::string> configs;
            std::vector<std::string> test_files;
            for (int run = 0; run < kRuns; ++run) {
                // A fresh Model per run: ModelObject::add_object() allocates with `new`, so these
                // objects do not share addresses with the previous run's, or with each other -
                // exactly the condition under which the old pointer-keyed map could reorder them.
                Model model;
                build_multi_object_model(model);

                const std::string test_file = (tmp_root / ("det_model_settings_" + std::to_string(run) + ".3mf")).string();
                test_files.push_back(test_file);

                StoreParams store_params;
                store_params.path     = test_file.c_str();
                store_params.model    = &model;
                store_params.config   = &store_config;
                store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
                REQUIRE(store_bbs_3mf(store_params));

                configs.push_back(extract_zip_entry(test_file, "Metadata/model_settings.config"));
            }

            THEN("Metadata/model_settings.config is not empty") {
                for (const std::string& c : configs)
                    REQUIRE(!c.empty());
            }

            THEN("every run's model_settings.config is byte-identical to the first") {
                for (int run = 1; run < kRuns; ++run) {
                    INFO("run " << run << " vs run 0");
                    CHECK(configs[run] == configs[0]);
                }
            }

            for (const std::string& f : test_files)
                boost::filesystem::remove(f);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Deft (slice-determinism, cause B): writes a real 3-colour painted-cube project 3MF to disk so
// the CLI can slice it several times and the resulting G-code compared. This is a scaled-down,
// self-contained stand-in for the "Bar B" fixture on origin/feat/imagemap-p2-imagefill
// (tests/libslic3r/test_image_fill.cpp, "Image Fill: write the Bar B project") - that branch's
// ImageFill feature is not present here, so the top face is painted directly through
// TriangleSelector rather than through image_fill_apply, but the shape of the fixture is the
// same: a cube, three colours, adjacent painted bands sharing mesh edges. That last property is
// what matters for cause B - two adjacent facets of DIFFERENT colours projecting to the exact
// same contour_idx/line_idx/position/length in MultiMaterialSegmentation.cpp's
// post_process_painted_lines is the tie post_process_painted_lines::comp used to leave to
// thread-arrival order (see PaintedLine::vol_idx/facet_idx and this file's own model_settings.config
// case above for the same family of bug in a different writer).
//
// A box x*y*z whose TOP face is an nx*ny grid, so a paint boundary can land exactly on a shared
// mesh edge instead of only ever inside one triangle. Adapted from test_color_split.cpp's
// make_grid_box (that file lives in this same test binary but its statics are not visible here).
static TriangleMesh det_make_grid_box(double x, double y, double z, int nx, int ny)
{
    indexed_triangle_set its;
    auto V = [&](double px, double py, double pz) { its.vertices.emplace_back(float(px), float(py), float(pz)); return int(its.vertices.size()) - 1; };
    const int b0 = V(0, 0, 0), b1 = V(x, 0, 0), b2 = V(x, y, 0), b3 = V(0, y, 0);
    std::vector<int> top((nx + 1) * (ny + 1));
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i)
            top[j * (nx + 1) + i] = V(x * i / nx, y * j / ny, z);
    auto T = [&](int a, int b, int c) { its.indices.emplace_back(a, b, c); };
    T(b0, b2, b1); T(b0, b3, b2);                                   // bottom (-Z)
    for (int j = 0; j < ny; ++j)                                    // top grid (+Z)
        for (int i = 0; i < nx; ++i) {
            int p = top[j * (nx + 1) + i], q = top[j * (nx + 1) + i + 1], r = top[(j + 1) * (nx + 1) + i + 1], s = top[(j + 1) * (nx + 1) + i];
            T(p, q, r); T(p, r, s);
        }
    auto side = [&](int bA, int bB, const std::vector<int> &edge) {
        T(bA, bB, edge.front());
        for (size_t k = 0; k + 1 < edge.size(); ++k) T(bB, edge[k + 1], edge[k]);
    };
    std::vector<int> e_front, e_right, e_back, e_left;
    for (int i = 0; i <= nx; ++i) e_front.push_back(top[i]);
    for (int j = 0; j <= ny; ++j) e_right.push_back(top[j * (nx + 1) + nx]);
    for (int i = nx; i >= 0; --i) e_back.push_back(top[ny * (nx + 1) + i]);
    for (int j = ny; j >= 0; --j) e_left.push_back(top[j * (nx + 1)]);
    side(b0, b1, e_front); side(b1, b2, e_right); side(b2, b3, e_back); side(b3, b0, e_left);
    return TriangleMesh(std::move(its));
}

TEST_CASE("Deft: write a 3-filament painted-cube project 3MF for the CLI slice-determinism gate", "[3mf][Determinism][barb]")
{
    // 30 mm, 60 columns x 20 rows on top (1200 cells, 2400 top facets): three colour bands of 20
    // columns each, still several millimetres wide (0.5 mm/column - well inside the slicer's
    // resolution because each band is 20 columns wide), but now with far more shared-edge colour
    // boundaries and far more painted facets landing on any one layer at once, which is what it
    // takes for tbb::parallel_for to actually split the facet range across several worker threads
    // instead of running it on one - the condition cause B's fix (PaintedLine::vol_idx/facet_idx)
    // exists for. The coarser 12x4 grid this fixture started with did not reproduce the bug even
    // WITHOUT the fix (negative control, 2026-09-07): too few facets per layer for the range to
    // split, so the old code happened to run single-threaded on that fixture regardless of the cap.
    const double        side = 30.;
    const int           nx = 60, ny = 20;
    TriangleMesh cube = det_make_grid_box(side, side, side, nx, ny);

    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "det_barb_cube";
    ModelVolume *volume = object->add_volume(cube);
    volume->name        = "cube";
    object->add_instance();
    object->ensure_on_bed();

    TriangleSelector selector(cube);
    // Top grid facets start right after the 2 bottom facets (see det_make_grid_box): cell (i, j)
    // is triangles 2 + 2*(j*nx + i) and +1. Colour by column band, so every one of the 3 interior
    // band boundaries (after column 4 and column 8) sits on a shared vertical mesh edge.
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const int band  = i / (nx / 3);   // 0, 1 or 2
            const int base  = 2 + 2 * (j * nx + i);
            selector.set_facet(base,     EnforcerBlockerType(band + 1));
            selector.set_facet(base + 1, EnforcerBlockerType(band + 1));
        }
    REQUIRE(volume->mmu_segmentation_facets.set(selector));

    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    for (const std::string& key : cfg.keys())
        if (const ConfigOption* opt = cfg.option(key); opt != nullptr && opt->type() == coEnums) {
            cfg.erase(key);
            cfg.option(key, true);
        }
    // Single physical nozzle, three filaments (AMS-style) - the P1S shape report B describes.
    // printer_model/printer_variant/printable_area mirror the single-filament control fixture
    // below (a Bambu Lab P1S 0.4 nozzle's published values) so the two projects this file writes
    // for the CLI slice-determinism gate share the same machine shape - the gate's whole point is
    // comparing "painted, 3 filaments" against "unpainted, 1 filament" on the report's own printer.
    cfg.set_num_extruders(1);
    cfg.set_num_filaments(3);
    cfg.option<ConfigOptionFloats>("nozzle_diameter")->values = {0.4};
    cfg.option<ConfigOptionStrings>("filament_colour")->values = {"#E01919", "#19B23F", "#1943E0"};
    cfg.set_key_value("printer_model",   new ConfigOptionString("Bambu Lab P1S"));
    cfg.set_key_value("printer_variant", new ConfigOptionString("0.4"));
    cfg.option<ConfigOptionPoints>("printable_area")->values = {
        {0., 0.}, {256., 0.}, {256., 256.}, {0., 256.}
    };

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string out = (tmp_root / "det_mmu_bar_b.3mf").string();

    StoreParams sp;
    sp.path     = out.c_str();
    sp.model    = &model;
    sp.config   = &cfg;
    sp.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(sp));
    WARN("Determinism Bar-B-style project written to " << out);
    // Left on disk on purpose - the CLI slice-determinism gate reads it from there.
}

// Deft (slice-determinism, control): the single-filament counterpart to the Bar B project above.
// Neither of cause A's or cause B's fixes should be reachable here - one object (so the
// object_id-sorted vector in _add_model_config_file_to_archive has one entry, in the same order a
// plain std::map<ModelObject const*, ...> would already have produced) and no mmu_segmentation_facets
// (so multi_material_segmentation_by_painting's custom_facets is empty for every extruder_idx and
// PaintedLineVisitor is never constructed) - so this project's slice is the negative control: it
// must already have been deterministic before this branch, and this branch must not change that.
// printer_model/printer_variant/bed_shape are set to a Bambu Lab P1S 0.4 nozzle's published values
// (resources/profiles/BBL/machine/Bambu Lab P1S 0.4 nozzle.json) directly in the project config
// rather than through the preset "inherits" chain, so a bare CLI slice sees the same machine shape
// report B was reproduced against without the CLI needing --load-settings to resolve presets by name.
TEST_CASE("Deft: write a single-filament P1S-shaped project 3MF as the slice-determinism control", "[3mf][Determinism]")
{
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "det_control_cube";
    object->add_volume(make_cube(30., 30., 30.))->name = "cube";
    object->add_instance();
    object->ensure_on_bed();

    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    for (const std::string& key : cfg.keys())
        if (const ConfigOption* opt = cfg.option(key); opt != nullptr && opt->type() == coEnums) {
            cfg.erase(key);
            cfg.option(key, true);
        }
    cfg.set_num_extruders(1);
    cfg.set_num_filaments(1);
    cfg.option<ConfigOptionFloats>("nozzle_diameter")->values  = {0.4};
    cfg.option<ConfigOptionStrings>("filament_colour")->values = {"#FFFFFF"};
    cfg.set_key_value("printer_model",   new ConfigOptionString("Bambu Lab P1S"));
    cfg.set_key_value("printer_variant", new ConfigOptionString("0.4"));
    cfg.option<ConfigOptionPoints>("printable_area")->values = {
        {0., 0.}, {256., 0.}, {256., 256.}, {0., 256.}
    };

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string out = (tmp_root / "det_control_p1s.3mf").string();

    StoreParams sp;
    sp.path     = out.c_str();
    sp.model    = &model;
    sp.config   = &cfg;
    sp.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(sp));
    WARN("Determinism control (single-filament P1S-shaped) project written to " << out);
    // Left on disk on purpose - the CLI slice-determinism gate reads it from there.
}

// Rewrites the archive at `path`, letting `edit` change the name or data of each entry; returns
// whether `edit` reported a change for any of them. miniz cannot edit in place and
// open_zip_writer truncates, so the entries are held across the switch.
static bool rewrite_3mf_entries(const std::string &path, const std::function<bool(std::string &name, std::string &data)> &edit)
{
    std::vector<std::pair<std::string, std::string>> entries;
    bool                                             changed = false;
    {
        mz_zip_archive zip;
        mz_zip_zero_struct(&zip);
        REQUIRE(open_zip_reader(&zip, path));
        const mz_uint n = mz_zip_reader_get_num_files(&zip);
        for (mz_uint i = 0; i < n; ++i) {
            mz_zip_archive_file_stat st;
            REQUIRE(mz_zip_reader_file_stat(&zip, i, &st));
            std::string name = st.m_filename;
            std::string data;
            if (st.m_uncomp_size > 0) {
                size_t size = 0;
                void  *mem  = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
                REQUIRE(mem != nullptr);
                data.assign(static_cast<const char *>(mem), size);
                mz_free(mem);
            }
            changed |= edit(name, data);
            entries.emplace_back(std::move(name), std::move(data));
        }
        close_zip_reader(&zip);
    }

    Zipper out(path);
    for (const auto &e : entries)
        out.add_entry(e.first, e.second.data(), e.second.size());
    out.finalize();
    return changed;
}

// Replaces the first occurrence of `from` in any entry whose name ends with `suffix`.
static bool replace_in_3mf_entry(const std::string &path, const std::string &suffix, const std::string &from, const std::string &to)
{
    bool replaced = false;
    rewrite_3mf_entries(path, [&](std::string &name, std::string &data) {
        if (replaced || !boost::algorithm::ends_with(name, suffix))
            return false;
        if (const size_t pos = data.find(from); pos != std::string::npos) {
            data.replace(pos, from.size(), to);
            replaced = true;
        }
        return replaced;
    });
    return replaced;
}

static void prepare_3mf_temp_dir()
{
    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
}

// Stores a one-plate project holding a cube whose first two facets are painted Extruder2 and
// Extruder3, which the exporter writes as paint_color="8" and paint_color="0C". Also paints
// support / seam / fuzzy on those facets so a round-trip can check all four streams.
static void store_painted_cube(const std::string &path, Model *out_model = nullptr)
{
    prepare_3mf_temp_dir();

    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "paint_cube";
    ModelVolume *volume = object->add_volume(make_cube(10., 10., 10.));
    volume->name        = "cube";
    object->add_instance();
    object->ensure_on_bed();

    {
        TriangleSelector selector(volume->mesh());
        selector.set_facet(0, EnforcerBlockerType::Extruder2);
        selector.set_facet(1, EnforcerBlockerType::Extruder3);
        REQUIRE(volume->mmu_segmentation_facets.set(selector));
    }
    {
        TriangleSelector selector(volume->mesh());
        selector.set_facet(0, EnforcerBlockerType::ENFORCER);
        REQUIRE(volume->supported_facets.set(selector));
    }
    {
        TriangleSelector selector(volume->mesh());
        selector.set_facet(1, EnforcerBlockerType::ENFORCER);
        REQUIRE(volume->seam_facets.set(selector));
    }
    {
        TriangleSelector selector(volume->mesh());
        selector.set_facet(0, EnforcerBlockerType::FUZZY_SKIN);
        REQUIRE(volume->fuzzy_skin_facets.set(selector));
    }

    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    PlateData          plate;
    plate.plate_index = 0;
    StoreParams        sp;
    sp.path            = path.c_str();
    sp.model           = &model;
    sp.config          = &cfg;
    sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    sp.plate_data_list.push_back(&plate);
    REQUIRE(store_bbs_3mf(sp));
    if (out_model != nullptr)
        *out_model = std::move(model);
}

// Loads `path` through the BBS importer into `model`, releasing the plates it returns.
static bool load_project(const std::string &path, Model &model, bool *is_bambu_studio = nullptr)
{
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ForwardCompatibilitySubstitutionRule::Enable};
    PlateDataPtrs             plates;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool loaded = load_bbs_3mf(path.c_str(), &config, &ctxt, &model, &plates, &project_presets, &is_bbl_3mf,
                                     &file_version, nullptr, LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence,
                                     nullptr, 0, is_bambu_studio);
    release_PlateData_list(plates);
    for (Preset *preset : project_presets)
        delete preset;
    return loaded;
}

static std::string make_temp_3mf_path(const std::string &name)
{
    prepare_3mf_temp_dir();
    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    return (tmp_root / name).string();
}

static ScopeGuard remove_file_guard(const std::string &path)
{
    return ScopeGuard([path]() {
        boost::system::error_code ec;
        boost::filesystem::remove(path, ec);
    });
}

TEST_CASE("A project with a plate id below 1 fails to load", "[3mf][Regression]")
{
    const int plate_id = GENERATE(0, -1);
    INFO("plater_id " << plate_id);

    const std::string path = make_temp_3mf_path("plate_id_" + std::to_string(plate_id) + ".3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_painted_cube(path);
    {
        Model model;
        REQUIRE(load_project(path, model));
    }

    REQUIRE(replace_in_3mf_entry(path, "model_settings.config", "key=\"plater_id\" value=\"1\"",
                                 "key=\"plater_id\" value=\"" + std::to_string(plate_id) + "\""));
    Model model;
    bool  loaded = true;
    REQUIRE_NOTHROW(loaded = load_project(path, model));
    REQUIRE_FALSE(loaded);
}

TEST_CASE("A gcode.3mf with a plate id below 1 fails to load from stream", "[3mf][Regression]")
{
    const int plate_id = GENERATE(0, -1);
    INFO("plater_id " << plate_id);

    const std::string path = make_temp_3mf_path("gcode_plate_id_" + std::to_string(plate_id) + ".3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_painted_cube(path);

    auto load_gcode = [&](bool expect_ok) {
        std::ifstream in(path, std::ios::binary);
        REQUIRE(in);
        Model              model;
        DynamicPrintConfig config;
        PlateDataPtrs      plates;
        Semver             version;
        ScopeGuard         release_plates([&plates]() { release_PlateData_list(plates); });
        bool               loaded = true;
        REQUIRE_NOTHROW(loaded = load_gcode_3mf_from_stream(in, &config, &model, &plates, &version));
        if (expect_ok)
            REQUIRE(loaded);
        else
            REQUIRE_FALSE(loaded);
    };

    load_gcode(true);
    REQUIRE(replace_in_3mf_entry(path, "model_settings.config", "key=\"plater_id\" value=\"1\"",
                                 "key=\"plater_id\" value=\"" + std::to_string(plate_id) + "\""));
    load_gcode(false);
}

TEST_CASE("A project with malformed paint data loads without the damaged facet", "[3mf][Regression]")
{
    const std::string path = make_temp_3mf_path("malformed_paint.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_painted_cube(path);
    // Split codes with no children behind them: the stream runs out mid-tree.
    REQUIRE(replace_in_3mf_entry(path, ".model", "paint_color=\"8\"", "paint_color=\"FFFFFFFFFFFFFFFF3\""));

    Model model;
    REQUIRE(load_project(path, model));
    REQUIRE(model.objects.size() == 1);
    const ModelVolume &volume = *model.objects.front()->volumes.front();
    const auto        &data   = volume.mmu_segmentation_facets.get_data();
    REQUIRE_FALSE(data.used_states[size_t(EnforcerBlockerType::Extruder2)]);
    REQUIRE(data.used_states[size_t(EnforcerBlockerType::Extruder3)]);

    TriangleSelector selector(volume.mesh());
    REQUIRE_NOTHROW(selector.deserialize(data));
    REQUIRE(selector.num_facets(EnforcerBlockerType::Extruder2) == 0);
    REQUIRE(selector.num_facets(EnforcerBlockerType::Extruder3) == 1);
}

TEST_CASE("A non-hex paint string drops only that facet", "[3mf][Regression]")
{
    const std::string path = make_temp_3mf_path("nonhex_paint.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_painted_cube(path);
    REQUIRE(replace_in_3mf_entry(path, ".model", "paint_color=\"8\"", "paint_color=\"zz\""));

    Model model;
    REQUIRE(load_project(path, model));
    REQUIRE(model.objects.size() == 1);
    const ModelVolume &volume = *model.objects.front()->volumes.front();
    const auto        &data   = volume.mmu_segmentation_facets.get_data();
    REQUIRE_FALSE(data.used_states[size_t(EnforcerBlockerType::Extruder2)]);
    REQUIRE(data.used_states[size_t(EnforcerBlockerType::Extruder3)]);

    TriangleSelector selector(volume.mesh());
    REQUIRE_NOTHROW(selector.deserialize(data));
    REQUIRE(selector.num_facets(EnforcerBlockerType::Extruder2) == 0);
    REQUIRE(selector.num_facets(EnforcerBlockerType::Extruder3) == 1);
}

TEST_CASE("Lowercase paint hex is accepted", "[3mf][Regression]")
{
    const std::string path = make_temp_3mf_path("lowercase_paint.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_painted_cube(path);
    REQUIRE(replace_in_3mf_entry(path, ".model", "paint_color=\"0C\"", "paint_color=\"0c\""));

    Model model;
    REQUIRE(load_project(path, model));
    REQUIRE(model.objects.size() == 1);
    const ModelVolume &volume = *model.objects.front()->volumes.front();
    const auto        &data   = volume.mmu_segmentation_facets.get_data();
    REQUIRE(data.used_states[size_t(EnforcerBlockerType::Extruder2)]);
    REQUIRE(data.used_states[size_t(EnforcerBlockerType::Extruder3)]);

    TriangleSelector selector(volume.mesh());
    REQUIRE_NOTHROW(selector.deserialize(data));
    REQUIRE(selector.num_facets(EnforcerBlockerType::Extruder2) == 1);
    REQUIRE(selector.num_facets(EnforcerBlockerType::Extruder3) == 1);
}

TEST_CASE("A painted cube round-trips mmu, seam, support and fuzzy paint", "[3mf][MMUPaint]")
{
    const std::string path = make_temp_3mf_path("painted_cube_roundtrip.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    Model             src_model;
    store_painted_cube(path, &src_model);

    Model dst_model;
    REQUIRE(load_project(path, dst_model));
    REQUIRE(dst_model.objects.size() == 1);
    const ModelVolume &src_vol = *src_model.objects.front()->volumes.front();
    const ModelVolume &dst_vol = *dst_model.objects.front()->volumes.front();
    REQUIRE(src_vol.mmu_segmentation_facets.equals(dst_vol.mmu_segmentation_facets));
    REQUIRE(src_vol.supported_facets.equals(dst_vol.supported_facets));
    REQUIRE(src_vol.seam_facets.equals(dst_vol.seam_facets));
    REQUIRE(src_vol.fuzzy_skin_facets.equals(dst_vol.fuzzy_skin_facets));
}

// Stores a project with one part made of `its`, every second triangle painted.
static void store_painted_mesh(const std::string &path, const indexed_triangle_set &its)
{
    prepare_3mf_temp_dir();
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "part";
    ModelVolume *volume = object->add_volume(TriangleMesh(its));
    object->add_instance();
    REQUIRE(volume->mesh().its.vertices.size() == its.vertices.size());

    TriangleSelector filaments(volume->mesh()), supports(volume->mesh());
    for (int i = 0; i < int(its.indices.size()); i += 2) {
        filaments.set_facet(i, i % 4 == 0 ? EnforcerBlockerType::Extruder2 : EnforcerBlockerType::Extruder3);
        supports.set_facet(i, i % 4 == 0 ? EnforcerBlockerType::BLOCKER : EnforcerBlockerType::ENFORCER);
    }
    REQUIRE(volume->mmu_segmentation_facets.set(filaments));
    REQUIRE(volume->supported_facets.set(supports));

    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    PlateData          plate;
    plate.plate_index = 0;
    StoreParams sp;
    sp.path     = path.c_str();
    sp.model    = &model;
    sp.config   = &cfg;
    sp.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    sp.plate_data_list.push_back(&plate);
    REQUIRE(store_bbs_3mf(sp));
}

TEST_CASE("Equal corners of another program's mesh are joined and the paint stays on its triangles", "[3mf][MMUPaint]")
{
    const std::string path    = make_temp_3mf_path("unshared_corners.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);

    indexed_triangle_set cube = make_cube(10., 10., 10.).its;
    REQUIRE(cube.vertices.size() == 8);
    indexed_triangle_set stored;
    size_t               joined_vertices = 8;
    SECTION("three corners for every triangle")
    {
        for (const auto &face : cube.indices) {
            const int first = int(stored.vertices.size());
            for (int i = 0; i < 3; ++i)
                stored.vertices.emplace_back(cube.vertices[face(i)]);
            stored.indices.emplace_back(first, first + 1, first + 2);
        }
    }
    SECTION("two whole cubes that touch keep their own corners")
    {
        stored = cube;
        for (const stl_vertex &v : cube.vertices)
            stored.vertices.emplace_back(v + stl_vertex(10.f, 0.f, 0.f));
        for (const auto &face : cube.indices)
            stored.indices.emplace_back(face(0) + 8, face(1) + 8, face(2) + 8);
        joined_vertices = 16;
    }
    store_painted_mesh(path, stored);

    // Our own file is the control, it is loaded as it was saved.
    Model own;
    REQUIRE(load_project(path, own));
    const ModelVolume &own_volume = *own.objects.front()->volumes.front();
    REQUIRE(own_volume.mesh().its.vertices.size() == stored.vertices.size());
    REQUIRE_FALSE(own_volume.mmu_segmentation_facets.empty());
    REQUIRE_FALSE(own_volume.supported_facets.empty());

    // The same file by another program.
    REQUIRE(replace_in_3mf_entry(path, "3dmodel.model", "<metadata name=\"Application\">", "<metadata name=\"Designer\">"));
    Model foreign;
    REQUIRE(load_project(path, foreign));
    REQUIRE(foreign.objects.size() == 1);
    const ModelVolume          &volume   = *foreign.objects.front()->volumes.front();
    const indexed_triangle_set &its      = volume.mesh().its;
    const indexed_triangle_set &expected = own_volume.mesh().its;
    CHECK(its.vertices.size() == joined_vertices);
    CHECK(volume.mesh().stats().open_edges == 0);
    REQUIRE(its.indices.size() == expected.indices.size());
    for (size_t i = 0; i < its.indices.size(); ++i) {
        CAPTURE(i);
        for (int corner = 0; corner < 3; ++corner)
            CHECK(its.vertices[its.indices[i](corner)] == expected.vertices[expected.indices[i](corner)]);
        CHECK(volume.mmu_segmentation_facets.get_triangle_as_string(int(i)) == own_volume.mmu_segmentation_facets.get_triangle_as_string(int(i)));
        CHECK(volume.supported_facets.get_triangle_as_string(int(i)) == own_volume.supported_facets.get_triangle_as_string(int(i)));
    }
}

TEST_CASE("Paint states 20, 200 and 255 round-trip through a 3MF byte-identically", "[3mf][MMUPaint][TriangleSelector]")
{
    const std::string path = make_temp_3mf_path("high_state_paint.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    prepare_3mf_temp_dir();

    Model        src_model;
    ModelObject *object = src_model.add_object();
    object->name        = "paint_cube";
    ModelVolume *volume = object->add_volume(make_cube(10., 10., 10.));
    volume->name        = "cube";
    object->add_instance();
    object->ensure_on_bed();

    const int states[3] = {20, 200, 255};
    {
        TriangleSelector selector(volume->mesh());
        for (int i = 0; i < 3; ++i)
            selector.set_facet(i, static_cast<EnforcerBlockerType>(states[i]));
        REQUIRE(volume->mmu_segmentation_facets.set(selector));
    }

    std::string hex[3];
    for (int i = 0; i < 3; ++i)
        hex[i] = volume->mmu_segmentation_facets.get_triangle_as_string(i);
    const auto src_data = volume->mmu_segmentation_facets.get_data();

    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    PlateData          plate;
    plate.plate_index = 0;
    StoreParams        sp;
    sp.path            = path.c_str();
    sp.model           = &src_model;
    sp.config          = &cfg;
    sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    sp.plate_data_list.push_back(&plate);
    REQUIRE(store_bbs_3mf(sp));

    Model dst_model;
    REQUIRE(load_project(path, dst_model));
    REQUIRE(dst_model.objects.size() == 1);
    const ModelVolume &dst_vol = *dst_model.objects.front()->volumes.front();
    REQUIRE(src_model.objects.front()->volumes.front()->mmu_segmentation_facets.equals(dst_vol.mmu_segmentation_facets));
    REQUIRE(dst_vol.mmu_segmentation_facets.get_data() == src_data);
    for (int i = 0; i < 3; ++i) {
        REQUIRE(dst_vol.mmu_segmentation_facets.get_triangle_as_string(i) == hex[i]);
        REQUIRE_FALSE(hex[i].empty());
    }

    TriangleSelector restored(dst_vol.mesh());
    REQUIRE_NOTHROW(restored.deserialize(dst_vol.mmu_segmentation_facets.get_data()));
    for (int i = 0; i < 3; ++i)
        REQUIRE(restored.num_facets(static_cast<EnforcerBlockerType>(states[i])) == 1);
}

TEST_CASE("The BambuStudio generator flag is set only for a BambuStudio Application stamp", "[3mf][Regression]")
{
    // Orca #16153 / D-13a: Edge stamps its own and Snapmaker Orca 3MFs as From_BBS, so
    // the substitution-dialog gate must key on the generator stamp, not From_BBS.
    const std::string path    = make_temp_3mf_path("generator_stamp.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_painted_cube(path);

    auto load_flag = [&](bool &flag) {
        Model model;
        flag          = true;
        const bool ok = load_project(path, model, &flag);
        REQUIRE(ok);
        return flag;
    };

    bool is_bambu = true;
    CHECK_FALSE(load_flag(is_bambu));

    auto stamp = [&path](const std::string &value) {
        return rewrite_3mf_entries(path, [&](std::string &name, std::string &data) {
            if (!boost::algorithm::ends_with(name, "3dmodel.model"))
                return false;
            const std::string key = "name=\"Application\">";
            const size_t      pos = data.find(key);
            if (pos == std::string::npos)
                return false;
            const size_t val_beg = pos + key.size();
            const size_t val_end = data.find("</metadata>", val_beg);
            if (val_end == std::string::npos)
                return false;
            data.replace(val_beg, val_end - val_beg, value);
            return true;
        });
    };

    REQUIRE(stamp("BambuStudio-02.03.00.70"));
    CHECK(load_flag(is_bambu));

    REQUIRE(stamp("Snapmaker_Orca-2.2.0"));
    CHECK_FALSE(load_flag(is_bambu));
}

TEST_CASE("A project whose components reference themselves fails to load", "[3mf][Regression]")
{
    // Point the assembly object's component back at itself. Without a visit cap the BFS
    // in _generate_current_object_list walks A→A forever. Do not add <regex>: rewrite
    // the objectid attributes with string find (D-03a).
    const std::string path    = make_temp_3mf_path("cyclic_components.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_painted_cube(path);

    REQUIRE(rewrite_3mf_entries(path, [](std::string &name, std::string &data) {
        if (!boost::algorithm::ends_with(name, "3dmodel.model"))
            return false;
        const size_t components = data.find("<components");
        if (components == std::string::npos)
            return false;
        const size_t object_tag = data.rfind("<object id=\"", components);
        if (object_tag == std::string::npos)
            return false;
        const size_t id_beg = object_tag + 12;
        const size_t id_end = data.find('"', id_beg);
        if (id_end == std::string::npos)
            return false;
        const std::string object_id = data.substr(id_beg, id_end - id_beg);
        const std::string key       = "objectid=\"";
        bool              changed   = false;
        for (size_t pos = data.find(key, components); pos != std::string::npos; pos = data.find(key, pos + key.size())) {
            const size_t val_beg = pos + key.size();
            const size_t val_end = data.find('"', val_beg);
            if (val_end == std::string::npos)
                break;
            data.replace(val_beg, val_end - val_beg, object_id);
            changed = true;
            pos     = val_beg + object_id.size();
        }
        return changed;
    }));

    Model model;
    bool  loaded = true;
    REQUIRE_NOTHROW(loaded = load_project(path, model));
    REQUIRE_FALSE(loaded);
}

TEST_CASE("Components that share an off-center mesh keep their placement", "[3mf][Regression]")
{
    // Orca #17942: the importer centers a mesh on its first use and shares it with every later component that uses
    // it, so each of those volumes has to apply the same centering shift before its component transform.
    // One box mesh (x 10..12, y 0..4, z 0..1) used by four components: rotated 90 degrees about X (its first use),
    // rotated the same way and moved 20 mm along X, scaled 2x along X and moved 40 mm, moved 80 mm.
    Model model;
    REQUIRE(load_project(std::string(TEST_DATA_DIR) + "/test_3mf/shared_mesh_components.3mf", model));
    REQUIRE(model.objects.size() == 1);
    const ModelVolumePtrs &volumes = model.objects.front()->volumes;
    REQUIRE(volumes.size() == 4);

    // Where each component puts the box, in object coordinates.
    const std::vector<std::pair<Vec3d, Vec3d>> expected = {
        { { 10., -1., 0. }, { 12., 0., 4. } },
        { { 30., -1., 0. }, { 32., 0., 4. } },
        { { 60., 0., 0. }, { 64., 4., 1. } },
        { { 90., 0., 0. }, { 92., 4., 1. } },
    };
    for (size_t i = 0; i < volumes.size(); ++i) {
        INFO("volume " << i);
        REQUIRE(volumes[i]->mesh_ptr() == volumes.front()->mesh_ptr());
        const BoundingBoxf3 box = volumes[i]->mesh().transformed_bounding_box(volumes[i]->get_matrix());
        for (int axis = 0; axis < 3; ++axis) {
            INFO("axis " << axis);
            CHECK(box.min(axis) == Approx(expected[i].first(axis)).margin(1e-6));
            CHECK(box.max(axis) == Approx(expected[i].second(axis)).margin(1e-6));
        }
    }
}

TEST_CASE("An object loads up to the component reference budget and fails past it", "[3mf][Regression]")
{
    // Orca #16059: at most 100000 component references are queued per object. Every reference besides
    // the cube's own points at an object the file does not define: it counts toward the budget, then
    // expands to nothing, so the object stays a single part whatever the count.
    for (const auto &[references, loads] : {std::pair<int, bool>{100000, true}, std::pair<int, bool>{100001, false}}) {
        INFO("component references " << references);
        const std::string path    = make_temp_3mf_path("component_budget_" + std::to_string(references) + ".3mf");
        const ScopeGuard  cleanup = remove_file_guard(path);
        store_painted_cube(path);

        std::string dangling;
        for (int i = 1; i < references; ++i)
            dangling += "<component objectid=\"999999\"/>";
        REQUIRE(rewrite_3mf_entries(path, [&dangling](std::string &name, std::string &data) {
            if (!boost::algorithm::ends_with(name, "3dmodel.model"))
                return false;
            const size_t pos = data.find("</components>");
            if (pos == std::string::npos)
                return false;
            data.insert(pos, dangling);
            return true;
        }));

        Model model;
        bool  loaded = !loads;
        REQUIRE_NOTHROW(loaded = load_project(path, model));
        REQUIRE(loaded == loads);
        if (loads) {
            REQUIRE(model.objects.size() == 1);
            CHECK(model.objects.front()->volumes.size() == 1);
        }
    }
}

// Object and volume config are written as double-quoted XML attributes. ConfigOptionString
// serializes C-style (so '"' becomes '\"' and a tab stays a tab); the 3MF writers must then
// XML-escape that serialized text. Unescaped quotes break the attribute; an unescaped tab is
// collapsed to a space by XML attribute-value normalization
// (https://www.w3.org/TR/REC-xml/#AVNormalize). source_file is a raw path, not a config option,
// so it needs the same attribute helper. Placed at EOF so it does not collide with draft PR #117,
// which inserts above the paint cases.
TEST_CASE("External bridge pattern fill order and global fill survive a 3MF round trip", "[3mf][Config][Bridge]")
{
    REQUIRE(PrintRegionConfig().has("bridge_pattern"));
    REQUIRE(PrintRegionConfig().has("bridge_fill_order"));
    REQUIRE(PrintRegionConfig().has("bridge_global_fill"));

    Model src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name = "bridge-pattern";
    ModelVolume *part = src_object->add_volume(make_cube(10., 10., 10.));
    part->name = "part";
    part->config.set_key_value("bridge_pattern", new ConfigOptionEnum<InfillPattern>(ipSpiralInset));
    part->config.set_key_value("bridge_fill_order", new ConfigOptionEnum<SurfaceFillOrder>(SurfaceFillOrder::Outward));
    part->config.set_key_value("bridge_global_fill", new ConfigOptionBool(true));
    src_object->add_instance();
    src_object->ensure_on_bed();

    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
    store_config.set_deserialize_strict({
        { "bridge_pattern", "contourconcentric" },
        { "bridge_fill_order", "inward" },
        { "bridge_global_fill", true },
    });

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string test_file = (tmp_root / "bridge_pattern_project.3mf").string();

    StoreParams store_params;
    store_params.path     = test_file.c_str();
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(store_params));

    Model                     dst_model;
    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset*>      project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    REQUIRE(load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets, &is_bbl_3mf, &file_version,
                         nullptr, LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence));
    release_PlateData_list(plate_data);
    boost::filesystem::remove(test_file);

    REQUIRE(dst_config.has("bridge_pattern"));
    CHECK(dst_config.opt_enum<InfillPattern>("bridge_pattern") == ipContourConcentric);
    CHECK(dst_config.opt_enum<SurfaceFillOrder>("bridge_fill_order") == SurfaceFillOrder::Inward);
    CHECK(dst_config.opt_bool("bridge_global_fill"));

    REQUIRE(dst_model.objects.size() == 1);
    REQUIRE(dst_model.objects.front()->volumes.size() == 1);
    const DynamicPrintConfig &part_config = dst_model.objects.front()->volumes.front()->config.get();
    REQUIRE(part_config.has("bridge_pattern"));
    CHECK(part_config.opt_enum<InfillPattern>("bridge_pattern") == ipSpiralInset);
    CHECK(part_config.opt_enum<SurfaceFillOrder>("bridge_fill_order") == SurfaceFillOrder::Outward);
    CHECK(part_config.opt_bool("bridge_global_fill"));
}

TEST_CASE("Wave bridge settings survive a 3MF round trip", "[3mf][Config][Bridge]")
{
    REQUIRE(PrintRegionConfig().has("cantilever_bridge_pattern"));
    REQUIRE(PrintRegionConfig().has("thick_wave_bridges"));
    REQUIRE(PrintRegionConfig().has("wave_bridge_speed"));

    Model src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name = "wave-bridges";
    ModelVolume *part = src_object->add_volume(make_cube(10., 10., 10.));
    part->name = "part";
    part->config.set_key_value("bridge_pattern", new ConfigOptionEnum<InfillPattern>(ipAuto));
    part->config.set_key_value("cantilever_bridge_pattern", new ConfigOptionEnum<InfillPattern>(ipWaveZigZag));
    part->config.set_key_value("thick_wave_bridges", new ConfigOptionBool(false));
    part->config.set_key_value("wave_bridge_speed", new ConfigOptionFloatsOrPercents{ FloatOrPercent{50, true} });
    src_object->add_instance();
    src_object->ensure_on_bed();

    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
    store_config.set_deserialize_strict({
        { "bridge_pattern", "wave" },
        { "cantilever_bridge_pattern", "onewayrectilinear" },
        { "thick_wave_bridges", false },
        { "wave_bridge_speed", "40%" },
    });

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string test_file = (tmp_root / "wave_bridge_project.3mf").string();

    StoreParams store_params;
    store_params.path     = test_file.c_str();
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(store_params));

    Model                     dst_model;
    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset*>      project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    REQUIRE(load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets, &is_bbl_3mf, &file_version,
                         nullptr, LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence));
    release_PlateData_list(plate_data);
    boost::filesystem::remove(test_file);

    REQUIRE(dst_config.has("bridge_pattern"));
    CHECK(dst_config.opt_enum<InfillPattern>("bridge_pattern") == ipWave);
    CHECK(dst_config.opt_enum<InfillPattern>("cantilever_bridge_pattern") == ipOneWayRectilinear);
    CHECK_FALSE(dst_config.opt_bool("thick_wave_bridges"));
    REQUIRE(dst_config.has("wave_bridge_speed"));
    CHECK(dst_config.option<ConfigOptionFloatsOrPercents>("wave_bridge_speed")->values.front() == FloatOrPercent{ 40, true });

    REQUIRE(dst_model.objects.size() == 1);
    REQUIRE(dst_model.objects.front()->volumes.size() == 1);
    const DynamicPrintConfig &part_config = dst_model.objects.front()->volumes.front()->config.get();
    REQUIRE(part_config.has("bridge_pattern"));
    CHECK(part_config.opt_enum<InfillPattern>("bridge_pattern") == ipAuto);
    CHECK(part_config.opt_enum<InfillPattern>("cantilever_bridge_pattern") == ipWaveZigZag);
    CHECK_FALSE(part_config.opt_bool("thick_wave_bridges"));
    REQUIRE(part_config.has("wave_bridge_speed"));
    CHECK(part_config.option<ConfigOptionFloatsOrPercents>("wave_bridge_speed")->values.front() == FloatOrPercent{ 50, true });
}

TEST_CASE("Volume config values with XML special characters survive a 3MF round trip", "[3mf][Regression]")
{
    const bool bbs_format   = GENERATE(false, true);
    const bool object_level = GENERATE(false, true);
    INFO((bbs_format ? "bbs" : "prusa"));
    INFO((object_level ? "object" : "volume"));

    const std::string special = "quoted \"value\" & <tag>\tcolumn";
    // Hard-coded independently of xml_escape_double_quotes_attribute_value so a double-escape
    // (turning &quot; into &amp;quot;) cannot hide behind the same helper.
    const std::string encoded = R"(quoted \&quot;value\&quot; &amp; &lt;tag>&#x9;column)";
    const std::string source_path    = "C:\\R&D\\\"x\".stl";
    const std::string encoded_source = R"(C:\R&amp;D\&quot;x&quot;.stl)";

    Model        src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name        = "xml_escape_vol";
    ModelVolume *part = src_object->add_volume(make_cube(10., 10., 10.));
    part->name                = "part";
    part->source.input_file   = source_path;
    ModelVolume *modifier = src_object->add_volume(make_cube(5., 5., 5.));
    modifier->name        = "mod";
    modifier->set_type(ModelVolumeType::PARAMETER_MODIFIER);
    if (object_level)
        src_object->config.set_key_value("notes", new ConfigOptionString(special));
    else
        modifier->config.set_key_value("notes", new ConfigOptionString(special));
    src_object->add_instance();
    src_object->ensure_on_bed();

    const std::string path = make_temp_3mf_path(std::string(bbs_format ? "cfg_escape_bbs_" : "cfg_escape_prusa_") +
                                                (object_level ? "object.3mf" : "volume.3mf"));
    const ScopeGuard  cleanup = remove_file_guard(path);

    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
    if (bbs_format) {
        StoreParams store_params;
        store_params.path     = path.c_str();
        store_params.model    = &src_model;
        store_params.config   = &store_config;
        store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary |
                                SaveStrategy::FullPathSources;
        REQUIRE(store_bbs_3mf(store_params));
    } else {
        REQUIRE(store_3mf(path.c_str(), &src_model, &store_config, true));
    }

    const std::string xml_entry = bbs_format ? "Metadata/model_settings.config" : "Metadata/Slic3r_PE_model.config";
    const std::string xml       = extract_zip_entry(path, xml_entry);
    REQUIRE_FALSE(xml.empty());
    REQUIRE(xml.find("key=\"notes\" value=\"" + encoded + "\"") != std::string::npos);
    REQUIRE(xml.find("key=\"source_file\" value=\"" + encoded_source + "\"") != std::string::npos);
    REQUIRE(xml.find("&amp;quot;") == std::string::npos);

    Model dst_model;
    if (bbs_format) {
        REQUIRE(load_project(path, dst_model));
    } else {
        DynamicPrintConfig        dst_config;
        ConfigSubstitutionContext ctxt{ForwardCompatibilitySubstitutionRule::Enable};
        REQUIRE(load_3mf(path.c_str(), dst_config, ctxt, &dst_model, false));
    }

    REQUIRE(dst_model.objects.size() == 1);
    REQUIRE(dst_model.objects.front()->volumes.size() == 2);
    const ModelObject *dst_object = dst_model.objects.front();
    const ModelVolume *dst_part   = nullptr;
    const ModelVolume *dst_mod    = nullptr;
    for (const ModelVolume *volume : dst_object->volumes) {
        if (volume->name == "part")
            dst_part = volume;
        else if (volume->name == "mod")
            dst_mod = volume;
    }
    REQUIRE(dst_part != nullptr);
    REQUIRE(dst_mod != nullptr);
    REQUIRE(dst_part->source.input_file == source_path);

    if (bbs_format) {
        if (object_level) {
            REQUIRE(dst_object->config.has("notes"));
            REQUIRE(dst_object->config.get().opt_string("notes") == special);
        } else {
            REQUIRE(dst_mod->is_modifier());
            REQUIRE(dst_mod->config.has("notes"));
            REQUIRE(dst_mod->config.get().opt_string("notes") == special);
        }
    }
    // Prusa 3mf.cpp is covered by the encoded-XML checks above. Its importer whitelist drops
    // ordinary keys such as notes (same as upstream Orca) but restores source_file.
}

// Escaping must be a no-op for values without ", &, <, CR, LF or tab, so a default project still
// writes byte-identical Metadata/model_settings.config across independently allocated Models.
TEST_CASE("A default project with plain values writes byte-identical model_settings.config", "[3mf][Regression]")
{
    prepare_3mf_temp_dir();
    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();

    auto make_plain = []() {
        Model        model;
        ModelObject *object = model.add_object();
        object->name        = "cube";
        object->add_volume(make_cube(10., 10., 10.))->name = "cube";
        object->add_instance();
        object->ensure_on_bed();
        return model;
    };

    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
    std::vector<std::string> configs;
    std::vector<std::string> files;
    for (int run = 0; run < 2; ++run) {
        Model             model     = make_plain();
        const std::string test_file = (tmp_root / ("plain_model_settings_" + std::to_string(run) + ".3mf")).string();
        files.push_back(test_file);
        StoreParams store_params;
        store_params.path     = test_file.c_str();
        store_params.model    = &model;
        store_params.config   = &store_config;
        store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
        REQUIRE(store_bbs_3mf(store_params));
        configs.push_back(extract_zip_entry(test_file, "Metadata/model_settings.config"));
    }
    const ScopeGuard cleanup([&files]() {
        for (const std::string &f : files)
            boost::filesystem::remove(f);
    });

    REQUIRE_FALSE(configs[0].empty());
    REQUIRE(configs[1] == configs[0]);
    REQUIRE(configs[0].find("key=\"name\" value=\"cube\"") != std::string::npos);
    REQUIRE(configs[0].find("&amp;") == std::string::npos);
    REQUIRE(configs[0].find("&quot;") == std::string::npos);
    REQUIRE(configs[0].find("&lt;") == std::string::npos);
}

// Precise Seam 3MF (Orca #12974 stage C). Catch2 v2 port of upstream test_precise_seam_3mf.cpp
// into this existing file so tests/*/CMakeLists.txt is untouched.
namespace {

constexpr std::array<ModelVolumeType, 6> precise_seam_types = {
    ModelVolumeType::PRECISE_SEAM_CENTER, ModelVolumeType::PRECISE_SEAM_LEFT,
    ModelVolumeType::PRECISE_SEAM_RIGHT,  ModelVolumeType::PRECISE_SEAM_ENFORCED,
    ModelVolumeType::PRECISE_SEAM_BLOCKED, ModelVolumeType::PRECISE_SEAM_NEUTRAL
};
// Literal entities and backslashes distinguish XML escaping from config serialization.
const std::string precise_seam_notes = "quoted \"value\" & <tag>\tcolumn\nnext line &amp; path\\file";

void populate_precise_seam_model(Model &model, bool all_modes, bool shared_mesh)
{
    auto *object = model.add_object();
    object->name = "seam round trip";
    auto *part = object->add_volume(make_cube(20, 20, 2));
    part->name = "printable";
    ModelVolume *first_helper = nullptr;
    const size_t n = all_modes ? precise_seam_types.size() : size_t(1);
    for (size_t i = 0; i < n; ++i) {
        auto *volume = shared_mesh && first_helper ? object->add_volume_with_shared_mesh(*first_helper) :
                                                    object->add_volume(make_cube(2, 3, 4));
        if (!first_helper)
            first_helper = volume;
        volume->name = "helper_" + std::to_string(i);
        volume->set_type(precise_seam_types[i]);
        Geometry::Transformation transform;
        transform.set_offset(Vec3d(3.0 * double(i), -2.0, 1.0));
        transform.set_rotation(Vec3d(0.0, 0.0, 0.1 * double(i + 1)));
        transform.set_scaling_factor(Vec3d(1.0, 1.2, 0.8));
        volume->set_transformation(transform);
        volume->config.set_key_value("extruder", new ConfigOptionInt(2));
        volume->config.set_key_value("sparse_infill_density", new ConfigOptionPercent(100.0 - 5.0 * double(i)));
        volume->config.set_key_value("notes", new ConfigOptionString(precise_seam_notes + std::to_string(i)));
    }
    object->add_instance();
}

void save_precise_seam_3mf(const std::string &path, bool bbs, Model &model, DynamicPrintConfig &config, bool shared_mesh)
{
    if (bbs) {
        StoreParams params;
        params.path     = path.c_str();
        params.model    = &model;
        params.config   = &config;
        params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
        if (shared_mesh)
            params.strategy = params.strategy | SaveStrategy::ShareMesh;
        REQUIRE(store_bbs_3mf(params));
    } else {
        REQUIRE(store_3mf(path.c_str(), &model, &config, false));
    }
}

void load_precise_seam_3mf(const std::string &path, bool bbs, Model &model, DynamicPrintConfig &config)
{
    ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::Enable};
    if (bbs) {
        PlateDataPtrs         plates;
        std::vector<Preset *> presets;
        bool                  is_bbl_3mf = false;
        Semver                version;
        const bool loaded = load_bbs_3mf(path.c_str(), &config, &substitutions, &model, &plates, &presets, &is_bbl_3mf,
                                         &version, nullptr, LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence);
        release_PlateData_list(plates);
        for (Preset *preset : presets)
            delete preset;
        REQUIRE(loaded);
    } else {
        REQUIRE(load_3mf(path.c_str(), config, substitutions, &model, false));
    }
}

std::string precise_seam_model_xml(const std::string &path, bool bbs)
{
    return extract_zip_entry(path, bbs ? "Metadata/model_settings.config" : "Metadata/Slic3r_PE_model.config");
}

void check_precise_seam_config(const ModelVolume &volume, size_t index = 0)
{
    REQUIRE(volume.config.has("extruder"));
    CHECK(volume.config.opt_int("extruder") == 2);
    REQUIRE(volume.config.has("sparse_infill_density"));
    CHECK_THAT(volume.config.opt_float("sparse_infill_density"), Catch::Matchers::WithinAbs(100.0 - 5.0 * double(index), 1e-9));
    REQUIRE(volume.config.has("notes"));
    CHECK(volume.config.get().opt_string("notes") == precise_seam_notes + std::to_string(index));
}

void check_precise_seam_modifier_config(const ModelVolume &volume, bool bbs, size_t index = 0)
{
    if (bbs) {
        check_precise_seam_config(volume, index);
    } else {
        // The Prusa importer whitelists extruder, but drops ordinary notes and infill settings.
        REQUIRE(volume.config.has("extruder"));
        CHECK(volume.config.opt_int("extruder") == 2);
        CHECK_FALSE(volume.config.has("sparse_infill_density"));
        CHECK_FALSE(volume.config.has("notes"));
    }
}

void check_precise_seam_geometry(const ModelVolume &before, const ModelVolume &after)
{
    REQUIRE(after.mesh().its.vertices.size() == before.mesh().its.vertices.size());
    CHECK(after.mesh().its.indices.size() == before.mesh().its.indices.size());
    std::vector<Vec3d> expected;
    for (const auto &v : before.mesh().its.vertices)
        expected.push_back(before.get_matrix() * v.cast<double>());
    for (const auto &v : after.mesh().its.vertices) {
        const Vec3d actual = after.get_matrix() * v.cast<double>();
        const auto  match  = std::find_if(expected.begin(), expected.end(), [&](const Vec3d &p) { return (p - actual).norm() < 1e-4; });
        REQUIRE(match != expected.end());
        expected.erase(match);
    }
    CHECK(expected.empty());
}

std::string remove_precise_seam_mode_metadata(std::string &xml)
{
    const auto key = xml.find("key=\"precise_seam_type\"");
    REQUIRE(key != std::string::npos);
    REQUIRE(xml.find("key=\"precise_seam_type\"", key + 1) == std::string::npos);
    const auto begin = xml.rfind("<metadata ", key);
    const auto end   = xml.find("/>", key);
    REQUIRE(begin != std::string::npos);
    REQUIRE(end != std::string::npos);
    const std::string result = xml.substr(begin, end + 2 - begin);
    xml.erase(begin, result.size());
    return result;
}

void replace_once_in(std::string &text, const std::string &from, const std::string &to)
{
    const auto pos = text.find(from);
    REQUIRE(pos != std::string::npos);
    REQUIRE(text.find(from, pos + from.size()) == std::string::npos);
    text.replace(pos, from.size(), to);
}

} // namespace

TEST_CASE("All Precise Seam types and dormant settings survive a 3MF round trip", "[PreciseSeam3mf][3mf]")
{
    const bool bbs    = GENERATE(true, false);
    const bool shared = GENERATE(false, true);
    CAPTURE(bbs, shared);

    prepare_3mf_temp_dir();
    const std::string path = make_temp_3mf_path(
        std::string("precise_seam_rt_") + (bbs ? "bbs_" : "prusa_") + (shared ? "shared_" : "copy_") +
        boost::filesystem::unique_path("%%%%%%%%").string() + ".3mf");
    const ScopeGuard cleanup = remove_file_guard(path);

    Model              source;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("filament_settings_id", new ConfigOptionStrings(std::vector<std::string>{"A", "B"}));
    config.set_key_value("filament_colour", new ConfigOptionStrings({ "#000000", "#FFFFFF" }));
    populate_precise_seam_model(source, true, shared);
    save_precise_seam_3mf(path, bbs, source, config, shared);

    const std::string xml   = precise_seam_model_xml(path, bbs);
    const std::string open  = bbs ? "<part " : "<volume ";
    const std::string close = bbs ? "</part>" : "</volume>";
    size_t            pos = 0, helpers = 0;
    while ((pos = xml.find(open, pos)) != std::string::npos) {
        const auto end = xml.find(close, pos);
        REQUIRE(end != std::string::npos);
        const auto block = xml.substr(pos, end - pos);
        if (block.find("key=\"precise_seam_type\"") != std::string::npos) {
            ++helpers;
            CHECK(block.find(bbs ? "subtype=\"modifier_part\"" : "value=\"ParameterModifier\"") != std::string::npos);
            for (const std::string key : {"extruder", "sparse_infill_density", "notes"}) {
                CAPTURE(key);
                CHECK(block.find("key=\"" + key + "\"") == std::string::npos);
                CHECK(block.find("key=\"precise_seam_config:" + key + "\"") != std::string::npos);
            }
        }
        pos = end + close.size();
    }
    REQUIRE(helpers == precise_seam_types.size());

    Model              destination;
    DynamicPrintConfig dest_config = DynamicPrintConfig::full_print_config();
    dest_config.set_key_value("filament_settings_id", new ConfigOptionStrings(std::vector<std::string>{"A", "B"}));
    dest_config.set_key_value("filament_colour", new ConfigOptionStrings({ "#000000", "#FFFFFF" }));
    load_precise_seam_3mf(path, bbs, destination, dest_config);
    REQUIRE(destination.objects.size() == 1);
    const auto &volumes = destination.objects.front()->volumes;
    REQUIRE(volumes.size() == 1 + precise_seam_types.size());
    CHECK(volumes.front()->is_model_part());
    for (size_t i = 0; i < precise_seam_types.size(); ++i) {
        CAPTURE(i);
        CHECK(volumes[i + 1]->type() == precise_seam_types[i]);
        CHECK(volumes[i + 1]->name == "helper_" + std::to_string(i));
        check_precise_seam_geometry(*source.objects.front()->volumes[i + 1], *volumes[i + 1]);
        check_precise_seam_config(*volumes[i + 1], i);
        if (shared && bbs)
            CHECK(volumes[i + 1]->mesh_ptr().get() == volumes[1]->mesh_ptr().get());
        volumes[i + 1]->set_type(ModelVolumeType::PARAMETER_MODIFIER);
    }

    const std::string converted_path = make_temp_3mf_path(
        std::string("precise_seam_converted_") + boost::filesystem::unique_path("%%%%%%%%").string() + ".3mf");
    const ScopeGuard converted_cleanup = remove_file_guard(converted_path);
    save_precise_seam_3mf(converted_path, bbs, destination, dest_config, shared);
    const std::string converted_xml = precise_seam_model_xml(converted_path, bbs);
    CHECK(converted_xml.find("key=\"precise_seam_type\"") == std::string::npos);
    CHECK(converted_xml.find("key=\"precise_seam_config:") == std::string::npos);

    Model              converted;
    DynamicPrintConfig converted_config = DynamicPrintConfig::full_print_config();
    converted_config.set_key_value("filament_settings_id", new ConfigOptionStrings(std::vector<std::string>{"A", "B"}));
    converted_config.set_key_value("filament_colour", new ConfigOptionStrings({ "#000000", "#FFFFFF" }));
    load_precise_seam_3mf(converted_path, bbs, converted, converted_config);
    REQUIRE(converted.objects.size() == 1);
    const auto &converted_volumes = converted.objects.front()->volumes;
    REQUIRE(converted_volumes.size() == volumes.size());
    for (size_t i = 0; i < precise_seam_types.size(); ++i) {
        CAPTURE(i);
        CHECK(converted_volumes[i + 1]->type() == ModelVolumeType::PARAMETER_MODIFIER);
        CHECK(converted_volumes[i + 1]->name == "helper_" + std::to_string(i));
        check_precise_seam_geometry(*volumes[i + 1], *converted_volumes[i + 1]);
        check_precise_seam_modifier_config(*converted_volumes[i + 1], bbs, i);
    }
}

TEST_CASE("Seam metadata restores only recognized modes on compatible base types", "[PreciseSeam3mf][3mf][Regression]")
{
    const bool bbs     = GENERATE(true, false);
    const int  variant = GENERATE(0, 1, 2, 3, 4, 5);
    CAPTURE(bbs, variant);

    prepare_3mf_temp_dir();
    const std::string original = make_temp_3mf_path(
        std::string("precise_seam_orig_") + boost::filesystem::unique_path("%%%%%%%%").string() + ".3mf");
    const std::string edited = make_temp_3mf_path(
        std::string("precise_seam_edit_") + boost::filesystem::unique_path("%%%%%%%%").string() + ".3mf");
    const ScopeGuard original_cleanup = remove_file_guard(original);
    const ScopeGuard edited_cleanup   = remove_file_guard(edited);

    Model              source;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("filament_settings_id", new ConfigOptionStrings(std::vector<std::string>{"A", "B"}));
    config.set_key_value("filament_colour", new ConfigOptionStrings({ "#000000", "#FFFFFF" }));
    populate_precise_seam_model(source, false, false);
    save_precise_seam_3mf(original, bbs, source, config, false);

    const std::string entry = bbs ? "Metadata/model_settings.config" : "Metadata/Slic3r_PE_model.config";
    {
        mz_zip_archive zip;
        mz_zip_zero_struct(&zip);
        REQUIRE(open_zip_reader(&zip, original));
        std::vector<std::pair<std::string, std::string>> entries;
        const mz_uint n = mz_zip_reader_get_num_files(&zip);
        for (mz_uint i = 0; i < n; ++i) {
            mz_zip_archive_file_stat st;
            REQUIRE(mz_zip_reader_file_stat(&zip, i, &st));
            std::string name = st.m_filename;
            std::string data;
            if (st.m_uncomp_size > 0) {
                size_t size = 0;
                void  *mem  = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
                REQUIRE(mem != nullptr);
                data.assign(static_cast<const char *>(mem), size);
                mz_free(mem);
            }
            entries.emplace_back(std::move(name), std::move(data));
        }
        close_zip_reader(&zip);

        auto found = std::find_if(entries.begin(), entries.end(), [&](const auto &e) {
            std::string n = e.first;
            std::replace(n.begin(), n.end(), '\\', '/');
            return n == entry;
        });
        REQUIRE(found != entries.end());
        std::string &xml = found->second;

        if (variant == 0 || variant == 1) {
            const std::string metadata = remove_precise_seam_mode_metadata(xml);
            const std::string tag      = bbs ? "part" : "volume";
            const auto        key      = xml.find("key=\"precise_seam_config:extruder\"");
            REQUIRE(key != std::string::npos);
            const auto start = xml.rfind("<" + tag + " ", key);
            REQUIRE(start != std::string::npos);
            if (bbs) {
                const auto end = xml.find("</part>", key);
                REQUIRE(end != std::string::npos);
                xml.insert(end, "<metadata key=\"part_type\" value=\"modifier_part\"/>");
            }
            const auto opening_end = xml.find('>', start);
            REQUIRE(opening_end != std::string::npos);
            const auto insertion = variant == 0 ? opening_end + 1 : xml.find("</" + tag + ">", key);
            REQUIRE(insertion != std::string::npos);
            xml.insert(insertion, metadata);
        } else if (variant == 2) {
            replace_once_in(xml, "value=\"precise_seam_center\"", "value=\"unknown_future_seam\"");
        } else if (variant == 3) {
            remove_precise_seam_mode_metadata(xml);
        } else if (variant == 4) {
            if (bbs)
                replace_once_in(xml, "subtype=\"modifier_part\"", "subtype=\"normal_part\"");
            else {
                replace_once_in(xml, "key=\"modifier\" value=\"1\"", "key=\"modifier\" value=\"0\"");
                replace_once_in(xml, "value=\"ParameterModifier\"", "value=\"ModelPart\"");
            }
        } else {
            remove_precise_seam_mode_metadata(xml);
            if (bbs)
                replace_once_in(xml, "subtype=\"modifier_part\"", "subtype=\"precise_seam_center\"");
            else
                replace_once_in(xml, "value=\"ParameterModifier\"", "value=\"precise_seam_center\"");
            for (const std::string key : {"extruder", "sparse_infill_density", "notes"})
                replace_once_in(xml, "key=\"precise_seam_config:" + key + "\"", "key=\"" + key + "\"");
        }

        Zipper out(edited);
        for (const auto &e : entries)
            out.add_entry(e.first, e.second.data(), e.second.size());
        out.finalize();
    }

    Model              destination;
    DynamicPrintConfig dest_config = DynamicPrintConfig::full_print_config();
    dest_config.set_key_value("filament_settings_id", new ConfigOptionStrings(std::vector<std::string>{"A", "B"}));
    dest_config.set_key_value("filament_colour", new ConfigOptionStrings({ "#000000", "#FFFFFF" }));
    load_precise_seam_3mf(edited, bbs, destination, dest_config);
    REQUIRE(destination.objects.size() == 1);
    REQUIRE(destination.objects.front()->volumes.size() == 2);
    const ModelVolume &helper = *destination.objects.front()->volumes[1];
    if (variant == 0 || variant == 1 || variant == 5) {
        CHECK(helper.type() == ModelVolumeType::PRECISE_SEAM_CENTER);
        if (variant == 5 && !bbs) {
            REQUIRE(helper.config.has("extruder"));
            CHECK(helper.config.opt_int("extruder") == 2);
            CHECK_FALSE(helper.config.has("sparse_infill_density"));
            CHECK_FALSE(helper.config.has("notes"));
        } else {
            check_precise_seam_config(helper);
        }
    } else {
        CHECK(helper.type() == (variant == 4 ? ModelVolumeType::MODEL_PART : ModelVolumeType::PARAMETER_MODIFIER));
        CHECK_FALSE(helper.config.has("extruder"));
        CHECK_FALSE(helper.config.has("sparse_infill_density"));
        CHECK_FALSE(helper.config.has("notes"));
    }
}

namespace {

// Poll until pred() holds or the deadline passes; avoids flaky fixed sleeps.
template<typename Pred>
bool wait_until(Pred pred, int timeout_ms)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return pred();
}

// Records callback invocations; the backup worker thread calls these too,
// so state lives in atomics.
struct BackupCallbackRecorder
{
    std::atomic<int> calls{0};
    std::atomic<int> last_action{-1};
    std::atomic<bool> saw_backup_response{false};
    std::function<void(int)> fn()
    {
        return [this](int action) {
            last_action.store(action);
            if (action == 1)
                saw_backup_response.store(true);
            calls.fetch_add(1);
        };
    }
};

} // namespace

// Reproduces the missed-notification stall from the shutdown race:
// a task queued while the callback is null loses its only
// m_ui_tasks.size()==1 notification, and after a fresh callback is
// installed the queue can never be drained again (EVT_BACKUP_POST never
// fires). set_post_callback must re-announce pending tasks on install.
TEST_CASE("backup ui-task notification survives null-callback window", "[3mf][bbs-backup]")
{
    BackupCallbackRecorder cb0, cb1;
    set_backup_interval(0);

    struct ClearBackupCallback
    {
        ~ClearBackupCallback() { set_backup_callback(nullptr); }
    } clear_on_exit;

    // Healthy cycle: task queued + announced (action 0), then consumed the
    // way the GUI does it; consumption triggers the backup response (action 1).
    set_backup_callback(cb0.fn());
    backup_soon();
    REQUIRE(wait_until([&] { return cb0.calls.load() > 0; }, 5000));
    REQUIRE(cb0.last_action.load() == 0);
    // The manager is a process-wide singleton: ui tasks left by earlier test
    // cases make the first announcement arrive before the worker has queued
    // our Backup task. Keep consuming (as the GUI does) until the backup
    // response (action 1) shows up, rather than assuming exactly one pass.
    REQUIRE(wait_until([&] {
        run_backup_ui_tasks();
        return cb0.saw_backup_response.load();
    }, 5000));

    // MainFrame::shutdown(): callback goes null. A task landing in the queue
    // in this window gets no notification (previously: crash, now: silence).
    set_backup_callback(nullptr);
    backup_soon();
    std::this_thread::sleep_for(std::chrono::seconds(2)); // let the worker queue it

    // New MainFrame installs a fresh callback: pending tasks must be
    // re-announced, otherwise backup stalls until process exit.
    set_backup_callback(cb1.fn());
    REQUIRE(wait_until([&] { return cb1.calls.load() > 0; }, 5000));
    REQUIRE(cb1.last_action.load() == 0);
}

// Orca #16306: a relationship must name a part the package actually contains. The writer used to
// fall back to /Metadata/plate_1.png whenever no cover image was set, so an export that wrote no
// plate thumbnail still declared one -- a dangling relationship a strict OPC reader may reject.
SCENARIO("thumbnail relationships are declared only for thumbnails that were written", "[3mf][thumbnail]")
{
    GIVEN("a project with one plate") {
        const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
        boost::filesystem::create_directories(tmp_root);
        Slic3r::set_temporary_dir(tmp_root.string());

        Model model;
        build_multi_object_model(model);

        DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
        for (const std::string& key : store_config.keys())
            if (const ConfigOption* opt = store_config.option(key); opt != nullptr && opt->type() == coEnums) {
                store_config.erase(key);
                store_config.option(key, true);
            }

        PlateData plate;
        plate.plate_index = 0;

        auto store = [&](const std::string& path, ThumbnailData* thumbnail) {
            StoreParams sp;
            sp.path            = path.c_str();
            sp.model           = &model;
            sp.config          = &store_config;
            sp.plate_data_list = { &plate };
            sp.thumbnail_data  = { thumbnail };
            sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
            return store_bbs_3mf(sp);
        };

        WHEN("no thumbnail is rendered") {
            const std::string test_file = (tmp_root / "rels_no_thumbnail.3mf").string();
            ThumbnailData     none;   // left invalid: nothing was rendered
            REQUIRE_FALSE(none.is_valid());
            REQUIRE(store(test_file, &none));

            THEN("the package declares no thumbnail relationship") {
                const std::string rels = extract_zip_entry(test_file, "_rels/.rels");
                CHECK(rels.find("3dmodel") != std::string::npos);        // the model is still declared
                CHECK(rels.find("plate_1.png") == std::string::npos);
                CHECK(rels.find("plate_1_small.png") == std::string::npos);
                CHECK(rels.find("thumbnail") == std::string::npos);
            }
            boost::filesystem::remove(test_file);
        }

        WHEN("a plate thumbnail is rendered") {
            const std::string test_file = (tmp_root / "rels_with_thumbnail.3mf").string();
            ThumbnailData     rendered;
            rendered.set(16, 16);
            rendered.pixels.assign(16 * 16 * 4, static_cast<unsigned char>(0xff));
            REQUIRE(rendered.is_valid());
            REQUIRE(store(test_file, &rendered));

            THEN("the relationships name it, and the parts are in the package") {
                const std::string rels = extract_zip_entry(test_file, "_rels/.rels");
                CHECK(rels.find("/Metadata/plate_1.png") != std::string::npos);
                CHECK(rels.find("/Metadata/plate_1_small.png") != std::string::npos);
                CHECK_FALSE(extract_zip_entry(test_file, "Metadata/plate_1.png").empty());
                CHECK_FALSE(extract_zip_entry(test_file, "Metadata/plate_1_small.png").empty());
            }
            boost::filesystem::remove(test_file);
        }
    }
}

// ---- Orca #16341: painter gizmos reset out-of-range paint states at load --------------------------
//
// A 3MF can carry any paint state in paint_seam / paint_fuzzy_skin / paint_supports. The seam,
// fuzzy skin and support gizmos colour each facet by indexing a table that only has entries up to
// the states they paint (seam BLOCKER, fuzzy skin FUZZY_SKIN, supports the Edge STABILIZER point
// state), so they now deserialize with that bound. These tests pin what the gizmos rely on: the
// loader keeps the crafted state as data, and deserialize() at each gizmo's bound drops it to NONE.

// The paint string a facet painted `state` is written as.
static std::string paint_string_for(EnforcerBlockerType state)
{
    Model        model;
    ModelObject *object = model.add_object();
    ModelVolume *volume = object->add_volume(make_cube(10., 10., 10.));
    TriangleSelector selector(volume->mesh());
    selector.set_facet(0, state);
    REQUIRE(volume->seam_facets.set(selector));
    const std::string out = volume->seam_facets.get_triangle_as_string(0);
    REQUIRE_FALSE(out.empty());
    return out;
}

TEST_CASE("Out-of-range seam, fuzzy skin and support paint states are dropped at each gizmo's bound", "[3mf][Regression][PaintBounds]")
{
    const std::string path    = make_temp_3mf_path("paint_state_out_of_range.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_painted_cube(path);

    // store_painted_cube() paints one ENFORCER facet in each of the three streams.
    const std::string enforcer = paint_string_for(EnforcerBlockerType::ENFORCER);
    const std::string state3   = paint_string_for(static_cast<EnforcerBlockerType>(3));
    const std::string state4   = paint_string_for(static_cast<EnforcerBlockerType>(4));
    const std::string blocker  = paint_string_for(EnforcerBlockerType::BLOCKER);
    REQUIRE(replace_in_3mf_entry(path, ".model", "paint_seam=\"" + enforcer + "\"", "paint_seam=\"" + state3 + "\""));
    REQUIRE(replace_in_3mf_entry(path, ".model", "paint_fuzzy_skin=\"" + enforcer + "\"", "paint_fuzzy_skin=\"" + blocker + "\""));
    REQUIRE(replace_in_3mf_entry(path, ".model", "paint_supports=\"" + enforcer + "\"", "paint_supports=\"" + state4 + "\""));

    Model model;
    REQUIRE(load_project(path, model));
    REQUIRE(model.objects.size() == 1);
    const ModelVolume &volume = *model.objects.front()->volumes.front();

    // The loader keeps the states as data; it is the gizmo that must not trust them.
    REQUIRE(volume.seam_facets.get_data().used_states[3]);
    REQUIRE(volume.fuzzy_skin_facets.get_data().used_states[size_t(EnforcerBlockerType::BLOCKER)]);
    REQUIRE(volume.supported_facets.get_data().used_states[4]);

    SECTION("seam (colour table NONE/ENFORCER/BLOCKER)")
    {
        TriangleSelector selector(volume.mesh());
        REQUIRE_NOTHROW(selector.deserialize(volume.seam_facets.get_data(), true, EnforcerBlockerType::BLOCKER));
        CHECK(selector.num_facets(static_cast<EnforcerBlockerType>(3)) == 0);
        CHECK(selector.num_facets(EnforcerBlockerType::ENFORCER) == 0);
        CHECK(selector.num_facets(EnforcerBlockerType::BLOCKER) == 0);
    }
    SECTION("fuzzy skin (single state FUZZY_SKIN)")
    {
        TriangleSelector selector(volume.mesh());
        REQUIRE_NOTHROW(selector.deserialize(volume.fuzzy_skin_facets.get_data(), true, EnforcerBlockerType::FUZZY_SKIN));
        CHECK(selector.num_facets(EnforcerBlockerType::BLOCKER) == 0);
        CHECK(selector.num_facets(EnforcerBlockerType::FUZZY_SKIN) == 0);
    }
    SECTION("supports (Edge: up to the STABILIZER point state)")
    {
        TriangleSelector selector(volume.mesh());
        REQUIRE_NOTHROW(selector.deserialize(volume.supported_facets.get_data(), true, EnforcerBlockerType::STABILIZER));
        CHECK(selector.num_facets(static_cast<EnforcerBlockerType>(4)) == 0);
        CHECK(selector.num_facets(EnforcerBlockerType::STABILIZER) == 0);
    }
}

// Edge adaptation: the support gizmo's bound is STABILIZER, not upstream's BLOCKER, so painted
// stabilizer points still load into the gizmo.
TEST_CASE("Support paint keeps STABILIZER points at the support gizmo's bound", "[3mf][Regression][PaintBounds]")
{
    const TriangleMesh mesh = make_cube(10., 10., 10.);
    TriangleSelector   painted(mesh);
    painted.set_facet(0, EnforcerBlockerType::ENFORCER);
    painted.set_facet(1, EnforcerBlockerType::BLOCKER);
    painted.set_facet(2, EnforcerBlockerType::STABILIZER);

    TriangleSelector restored(mesh);
    REQUIRE_NOTHROW(restored.deserialize(painted.serialize(), true, EnforcerBlockerType::STABILIZER));
    CHECK(restored.num_facets(EnforcerBlockerType::ENFORCER) == 1);
    CHECK(restored.num_facets(EnforcerBlockerType::BLOCKER) == 1);
    CHECK(restored.num_facets(EnforcerBlockerType::STABILIZER) == 1);
}

// ---- Orca #16307: the no-light thumbnail has its own status flag ---------------------------------
//
// The no-light pass used to mark thumbnail_status, so a plate whose own thumbnail was not rendered
// (only on disk) lost Metadata/plate_N.png, and a rendered no-light thumbnail was written a second
// time from no_light_thumbnail_file.

static int count_zip_entries_named(const std::string &zip_path, const std::string &entry_name)
{
    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    if (!open_zip_reader(&archive, zip_path))
        return -1;
    int           count = 0;
    const mz_uint n     = mz_zip_reader_get_num_files(&archive);
    for (mz_uint i = 0; i < n; ++i) {
        mz_zip_archive_file_stat st;
        if (mz_zip_reader_file_stat(&archive, i, &st) && entry_name == st.m_filename)
            ++count;
    }
    close_zip_reader(&archive);
    return count;
}

static void write_binary_file(const std::string &path, const std::string &body)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << body;
}

SCENARIO("A rendered no-light thumbnail does not suppress the plate thumbnail", "[3mf][thumbnail]")
{
    GIVEN("a plate whose no-light thumbnail is rendered and whose plate thumbnail is only on disk") {
        prepare_3mf_temp_dir();
        Model model;
        build_multi_object_model(model);
        // Same store config as the thumbnail-relationship scenario above.
        DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
        for (const std::string &key : cfg.keys())
            if (const ConfigOption *opt = cfg.option(key); opt != nullptr && opt->type() == coEnums) {
                cfg.erase(key);
                cfg.option(key, true);
            }

        // Only the bytes matter: the exporter copies these files into the archive verbatim.
        const std::string plate_png         = make_temp_3mf_path("no_light_plate_1.png");
        const std::string no_light_png      = make_temp_3mf_path("no_light_disk_1.png");
        const ScopeGuard  cleanup_plate     = remove_file_guard(plate_png);
        const ScopeGuard  cleanup_no_light  = remove_file_guard(no_light_png);
        const std::string plate_png_body    = std::string("\x89PNG\r\n\x1a\n", 8) + "plate-1-thumbnail-from-disk";
        const std::string no_light_png_body = std::string("\x89PNG\r\n\x1a\n", 8) + "no-light-thumbnail-from-disk";
        write_binary_file(plate_png, plate_png_body);
        write_binary_file(no_light_png, no_light_png_body);
        REQUIRE(boost::filesystem::exists(plate_png));
        REQUIRE(boost::filesystem::exists(no_light_png));

        PlateData plate;
        plate.plate_index             = 0;
        plate.thumbnail_file          = plate_png;
        plate.no_light_thumbnail_file = no_light_png;

        ThumbnailData plate_thumbnail; // nothing was rendered for the plate itself
        ThumbnailData no_light_thumbnail;
        no_light_thumbnail.set(16, 16);
        no_light_thumbnail.pixels.assign(16 * 16 * 4, static_cast<unsigned char>(0xff));
        REQUIRE_FALSE(plate_thumbnail.is_valid());
        REQUIRE(no_light_thumbnail.is_valid());

        WHEN("the project is written") {
            const std::string test_file = make_temp_3mf_path("no_light_thumbnail_status.3mf");
            const ScopeGuard  cleanup   = remove_file_guard(test_file);
            StoreParams       sp;
            sp.path                    = test_file.c_str();
            sp.model                   = &model;
            sp.config                  = &cfg;
            sp.plate_data_list         = { &plate };
            sp.thumbnail_data          = { &plate_thumbnail };
            sp.no_light_thumbnail_data = { &no_light_thumbnail };
            sp.strategy                = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
            REQUIRE(store_bbs_3mf(sp));

            THEN("the plate thumbnail is still copied in from disk") {
                CHECK(extract_zip_entry(test_file, "Metadata/plate_1.png") == plate_png_body);
            }
            THEN("the rendered no-light thumbnail is written once, not again from disk") {
                CHECK(count_zip_entries_named(test_file, "Metadata/plate_no_light_1.png") == 1);
                const std::string got = extract_zip_entry(test_file, "Metadata/plate_no_light_1.png");
                CHECK_FALSE(got.empty());
                CHECK(got != no_light_png_body);
            }
        }
    }
}

namespace {

struct TempBackupDir
{
    boost::filesystem::path path;
    TempBackupDir(const char *tag)
        : path(boost::filesystem::temp_directory_path() / boost::filesystem::unique_path(std::string(tag) + "_%%%%%%%%"))
    {
        boost::filesystem::create_directories(path);
    }
    ~TempBackupDir()
    {
        boost::system::error_code ec;
        boost::filesystem::remove_all(path, ec);
    }
};

} // namespace

// Every "return false" that leaves origin empty is an instruction to the caller to
// remove_all() the backup directory (Plater.cpp's EVT_RESTORE_PROJECT handler).
TEST_CASE("has_restore_data claims the lock when lock.txt cannot be interpreted", "[3mf]")
{
    TempBackupDir               outer("orca_lock");
    boost::filesystem::path     backup = outer.path / "backup";
    REQUIRE(boost::filesystem::create_directory(backup));
    std::ofstream((backup / ".3mf").string()) << "stand-in for the backed-up project";

    SECTION("an empty lock.txt holds no pid")
    {
        std::ofstream lock((backup / "lock.txt").string());
        lock.close();
        REQUIRE(boost::filesystem::file_size(backup / "lock.txt") == 0);

        std::string path = backup.string(), origin;
        bool        has  = true;
        REQUIRE_NOTHROW(has = has_restore_data(path, origin));
        CHECK_FALSE(has);
        CHECK(origin == "<lock>");
    }

    SECTION("lock.txt holds something that is not a pid")
    {
        std::ofstream((backup / "lock.txt").string()) << "not-a-pid";

        std::string path = backup.string(), origin;
        bool        has  = true;
        REQUIRE_NOTHROW(has = has_restore_data(path, origin));
        CHECK_FALSE(has);
        CHECK(origin == "<lock>");
    }
}

#ifndef _WIN32
TEST_CASE("has_restore_data claims the lock when lock.txt cannot be read", "[3mf]")
{
    if (::geteuid() == 0) {
        SUCCEED("root ignores the file permissions this test depends on");
        return;
    }

    TempBackupDir               outer("orca_lock");
    boost::filesystem::path     backup = outer.path / "backup";
    REQUIRE(boost::filesystem::create_directory(backup));
    std::ofstream((backup / ".3mf").string()) << "stand-in for the backed-up project";
    std::ofstream((backup / "lock.txt").string()) << "1";
    boost::system::error_code mode_ec;
    boost::filesystem::permissions(backup / "lock.txt", boost::filesystem::no_perms, mode_ec);

    boost::nowide::ifstream probe((backup / "lock.txt").string());
    if (probe.good()) {
        SUCCEED("this filesystem does not enforce file read permissions");
        return;
    }

    std::string path = backup.string(), origin;
    bool        has  = true;
    REQUIRE_NOTHROW(has = has_restore_data(path, origin));
    CHECK_FALSE(has);
    CHECK(origin == "<lock>");
    boost::filesystem::permissions(backup / "lock.txt", boost::filesystem::owner_all, mode_ec);
}
#endif

#ifdef _WIN32
// Windows has no mode bits to take away; a lock.txt another process holds open with no sharing
// cannot be read either, which is the same "state unknown" case.
TEST_CASE("has_restore_data claims the lock when lock.txt cannot be read (Windows)", "[3mf]")
{
    TempBackupDir               outer("orca_lock");
    boost::filesystem::path     backup = outer.path / "backup";
    REQUIRE(boost::filesystem::create_directory(backup));
    std::ofstream((backup / ".3mf").string()) << "stand-in for the backed-up project";
    std::ofstream((backup / "lock.txt").string()) << "1";

    struct ExclusiveHandle
    {
        HANDLE h;
        explicit ExclusiveHandle(const boost::filesystem::path &p)
            : h(::CreateFileW(p.wstring().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
        ~ExclusiveHandle() { if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h); }
    } exclusive(backup / "lock.txt");
    REQUIRE(exclusive.h != INVALID_HANDLE_VALUE);

    boost::nowide::ifstream probe((backup / "lock.txt").string());
    REQUIRE_FALSE(probe.good());
    probe.close();

    std::string path = backup.string(), origin;
    bool        has  = true;
    REQUIRE_NOTHROW(has = has_restore_data(path, origin));
    CHECK_FALSE(has);
    CHECK(origin == "<lock>");
}
#endif
TEST_CASE("has_restore_data leaves a spent backup collectable", "[3mf]")
{
    TempBackupDir           outer("orca_spent");
    boost::filesystem::path backup = outer.path / "backup";
    REQUIRE(boost::filesystem::create_directory(backup));

    SECTION("no lock and no project")
    {
        std::string path = backup.string(), origin;
        CHECK_FALSE(has_restore_data(path, origin));
        CHECK(origin.empty());
    }

    SECTION("a lock from a process that is not us, and no project")
    {
        std::ofstream((backup / "lock.txt").string()) << "1";

        std::string path = backup.string(), origin;
        CHECK_FALSE(has_restore_data(path, origin));
        CHECK(origin.empty());
    }

    SECTION("the directory does not exist at all")
    {
        std::string path = (outer.path / "gone").string(), origin;
        CHECK_FALSE(has_restore_data(path, origin));
        CHECK(origin.empty());
    }
}

// Edgebuild job 306: with temporary_dir() unset the backup folder resolves to "/snapmaker_orca_model",
// read-only on macOS. The project settings could not be extracted, the load still reported success with
// an empty config, and the caller's first option read dereferenced null. A folder under a regular file
// cannot be created on any platform, root or not, so it stands in for the read-only one here.
TEST_CASE("A project loads without crashing when the temporary dir is not writable", "[3mf][Regression]")
{
    struct RestoreTemporaryDir
    {
        std::string saved = Slic3r::temporary_dir();
        ~RestoreTemporaryDir() { Slic3r::set_temporary_dir(saved); }
    } restore_temporary_dir;

    TempBackupDir                 outer("orca_unwritable");
    const boost::filesystem::path blocker = outer.path / "not_a_dir";
    std::ofstream(blocker.string()) << "a file where the temporary dir would be";
    const std::string unwritable = (blocker / "tmp").string();
    Slic3r::set_temporary_dir(unwritable);

    const std::string         path = std::string(TEST_DATA_DIR) + "/stabilizers/stabilizer_v1.3mf";
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt(ForwardCompatibilitySubstitutionRule::EnableSilent);
    PlateDataPtrs             plate_data;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl = false;
    Semver                    file_version;
    Model                     model;
    auto load = [&]() {
        return load_bbs_3mf(path.c_str(), &config, &ctxt, &model, &plate_data, &project_presets, &is_bbl, &file_version, nullptr,
                            LoadStrategy::LoadModel | LoadStrategy::LoadConfig);
    };

    SECTION("the backup folder falls back to the system temp folder")
    {
        bool ok = false;
        REQUIRE_NOTHROW(ok = load());
        release_PlateData_list(plate_data);
        REQUIRE(ok);
        REQUIRE_FALSE(model.objects.empty());
        // The project settings came through, so reading one does not dereference null.
        REQUIRE(config.option("stabilizer_supports") != nullptr);
        CHECK(config.opt_enum<StabilizerMode>("stabilizer_supports") == smOff);
        const std::string backup = model.get_backup_path();
        CHECK_FALSE(boost::algorithm::starts_with(backup, unwritable));
        CHECK(boost::filesystem::is_directory(backup));
        model.remove_backup_path_if_exist();
    }

    SECTION("a backup folder the caller chose and cannot be written fails the load")
    {
        model.set_backup_path((blocker / "backup").string());
        bool ok = true;
        REQUIRE_NOTHROW(ok = load());
        release_PlateData_list(plate_data);
        CHECK_FALSE(ok);
        model.set_backup_path("detach");
    }
}

// Project strip (tests/design_multi_project_sidebar.md): session restore writes every open project at exit as a 3MF
// (project_park_save_strategy) and brings it back at the next start as its 3MF is opened (project_park_load_strategy). P4
// switches keep each project live and never use it. What a restart must not lose: objects, parts and modifiers with their
// settings and transforms, colour / support / seam paint, the plates (names, the lock), the project settings that live
// outside the presets, and the presets embedded in it.
TEST_CASE("A session snapshot of a project comes back as it was", "[3mf][ProjectStrip]")
{
    prepare_3mf_temp_dir();
    const std::string path    = make_temp_3mf_path("project_strip_park.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);

    Model        src;
    ModelObject *a = src.add_object();
    a->name        = "body";
    ModelVolume *a_main = a->add_volume(make_cube(20., 20., 10.));
    a_main->name        = "body";
    ModelVolume *a_part = a->add_volume(make_cylinder(4., 12.));
    a_part->name        = "peg";
    a_part->set_offset(Vec3d(5., 5., 10.));
    ModelVolume *a_mod = a->add_volume(make_cube(6., 6., 6.), ModelVolumeType::PARAMETER_MODIFIER);
    a_mod->name        = "dense";
    a_mod->config.set_key_value("sparse_infill_density", new ConfigOptionPercent(60));
    a->config.set_key_value("wall_loops", new ConfigOptionInt(4));
    a->add_instance();
    a->ensure_on_bed();
    {
        TriangleSelector selector(a_main->mesh());
        selector.set_facet(0, EnforcerBlockerType::Extruder2);
        selector.set_facet(3, EnforcerBlockerType::Extruder3);
        REQUIRE(a_main->mmu_segmentation_facets.set(selector));
    }
    {
        TriangleSelector selector(a_main->mesh());
        selector.set_facet(1, EnforcerBlockerType::ENFORCER);
        selector.set_facet(2, EnforcerBlockerType::BLOCKER);
        REQUIRE(a_main->supported_facets.set(selector));
    }
    {
        TriangleSelector selector(a_main->mesh());
        selector.set_facet(5, EnforcerBlockerType::ENFORCER);
        REQUIRE(a_main->seam_facets.set(selector));
    }
    ModelObject *b = src.add_object();
    b->name        = "pillar";
    b->add_volume(make_cylinder(5., 30.))->name = "pillar";
    ModelInstance *b_inst = b->add_instance();
    b_inst->set_offset(Vec3d(260., 40., 0.));
    b_inst->set_rotation(Vec3d(0., 0., 0.5));
    b->ensure_on_bed();

    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_key_value("filament_colour", new ConfigOptionStrings({ "#FF0000", "#00AE42", "#2850E0" }));
    cfg.set_key_value("flush_volumes_matrix", new ConfigOptionFloats({ 0., 140., 230., 160., 0., 180., 210., 170., 0. }));
    cfg.set_key_value("mixed_filament_definitions", new ConfigOptionString("1,2,50,0,1"));
    cfg.set_key_value("extruder_rack_nozzle_override", new ConfigOptionStrings({ "", "0.4:high_flow,0.6" }));
    cfg.set_key_value("layer_height", new ConfigOptionFloat(0.16));

    // A filament preset saved into the project ("@project" presets travel with it).
    Preset embedded(Preset::TYPE_FILAMENT, "Project PLA", false);
    embedded.config = DynamicPrintConfig::full_print_config();
    embedded.config.set_key_value("filament_settings_id", new ConfigOptionStrings({ "Project PLA" }));
    embedded.config.set_key_value("nozzle_temperature", new ConfigOptionInts({ 213 }));

    // Three plates: the first holds the body, the second (locked, named) the pillar, the third is empty.
    std::vector<PlateData> plates(3);
    for (int i = 0; i < 3; ++i) {
        plates[i].plate_index = i;
        plates[i].locked      = false;
    }
    plates[0].objects_and_instances.emplace_back(0, 0);
    plates[1].objects_and_instances.emplace_back(1, 0);
    plates[1].locked     = true;
    plates[1].plate_name = "pillars";

    StoreParams sp;
    sp.path     = path;
    sp.model    = &src;
    sp.config   = &cfg;
    sp.strategy = project_park_save_strategy() | SaveStrategy::Zip64; // as Plater::export_3mf adds it
    sp.project_presets.push_back(&embedded);
    for (PlateData &p : plates)
        sp.plate_data_list.push_back(&p);
    REQUIRE(store_bbs_3mf(sp));

    Model                     dst;
    DynamicPrintConfig        dst_cfg;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             dst_plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    ScopeGuard                release([&dst_plates, &presets, &dst]() {
        release_PlateData_list(dst_plates);
        for (Preset *p : presets)
            delete p;
        dst.remove_backup_path_if_exist();
    });
    // As Plater::priv::load_files reads a project 3MF: the park load strategy plus the version check it adds.
    REQUIRE(load_bbs_3mf(path.c_str(), &dst_cfg, &ctxt, &dst, &dst_plates, &presets, &is_bbl_3mf, &file_version, nullptr,
                         project_park_load_strategy() | LoadStrategy::CheckVersion));

    SECTION("objects, parts, modifiers, their settings and where they are")
    {
        REQUIRE(dst.objects.size() == 2);
        for (size_t o = 0; o < 2; ++o) {
            const ModelObject *s = src.objects[o];
            const ModelObject *d = dst.objects[o];
            INFO("object " << s->name);
            CHECK(d->name == s->name);
            REQUIRE(d->volumes.size() == s->volumes.size());
            REQUIRE(d->instances.size() == s->instances.size());
            for (size_t v = 0; v < s->volumes.size(); ++v) {
                INFO("volume " << s->volumes[v]->name);
                CHECK(d->volumes[v]->name == s->volumes[v]->name);
                CHECK(d->volumes[v]->type() == s->volumes[v]->type());
                CHECK(d->volumes[v]->mesh().its.indices.size() == s->volumes[v]->mesh().its.indices.size());
                CHECK(d->volumes[v]->mesh().its.vertices.size() == s->volumes[v]->mesh().its.vertices.size());
            }
            const BoundingBoxf3 sb = s->instance_bounding_box(0);
            const BoundingBoxf3 db = d->instance_bounding_box(0);
            CHECK(db.min.isApprox(sb.min, 1e-4));
            CHECK(db.max.isApprox(sb.max, 1e-4));
        }
        const ModelObject *d = dst.objects[0];
        REQUIRE(d->config.has("wall_loops"));
        CHECK(d->config.opt_int("wall_loops") == 4);
        REQUIRE(d->volumes[2]->config.has("sparse_infill_density"));
        CHECK(d->volumes[2]->config.get().option<ConfigOptionPercent>("sparse_infill_density")->value == 60.);
    }

    SECTION("colour, support and seam paint")
    {
        REQUIRE(dst.objects.size() == 2);
        const ModelVolume *d = dst.objects[0]->volumes[0];
        CHECK(d->mmu_segmentation_facets.equals(a_main->mmu_segmentation_facets));
        CHECK(d->supported_facets.equals(a_main->supported_facets));
        CHECK(d->seam_facets.equals(a_main->seam_facets));
        CHECK_FALSE(d->mmu_segmentation_facets.empty());
        CHECK(dst.objects[0]->volumes[1]->mmu_segmentation_facets.empty());
    }

    SECTION("plates and the lock")
    {
        REQUIRE(dst_plates.size() == 3);
        CHECK_FALSE(dst_plates[0]->locked);
        CHECK(dst_plates[1]->locked);
        CHECK(dst_plates[1]->plate_name == "pillars");
        CHECK_FALSE(dst_plates[2]->locked);
    }

    SECTION("the project settings outside the presets")
    {
        for (const char *key : { "filament_colour", "flush_volumes_matrix", "mixed_filament_definitions", "extruder_rack_nozzle_override",
                                 "layer_height" }) {
            INFO("option " << key);
            REQUIRE(dst_cfg.has(key));
            CHECK(*dst_cfg.option(key) == *cfg.option(key));
        }
    }

    SECTION("the embedded preset")
    {
        REQUIRE(presets.size() == 1);
        CHECK(presets[0]->type == Preset::TYPE_FILAMENT);
        CHECK(presets[0]->name == "Project PLA");
        CHECK(presets[0]->is_project_embedded);
        REQUIRE(presets[0]->config.has("nozzle_temperature"));
        CHECK(presets[0]->config.option<ConfigOptionInts>("nozzle_temperature")->values == std::vector<int>{ 213 });
    }

    SECTION("the snapshot is a project file, not a backup: it holds its own meshes")
    {
        // A crash backup (SaveStrategy::Backup) leaves the meshes out of its .3mf; a parked project must not, or it would
        // depend on the backup folder the next project's load removes.
        mz_zip_archive archive;
        mz_zip_zero_struct(&archive);
        REQUIRE(open_zip_reader(&archive, path));
        bool has_object_model = false;
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&archive); ++i) {
            mz_zip_archive_file_stat stat;
            if (mz_zip_reader_file_stat(&archive, i, &stat) && boost::algorithm::starts_with(std::string(stat.m_filename), "3D/Objects/"))
                has_object_model = true;
        }
        close_zip_reader(&archive);
        CHECK(has_object_model);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Errors in the project exporter the Rust port turned up.

namespace {

// The entry names of a zip file.
std::vector<std::string> zip_entry_names(const std::string &path)
{
    std::vector<std::string> names;
    mz_zip_archive           zip;
    mz_zip_zero_struct(&zip);
    REQUIRE(open_zip_reader(&zip, path));
    const mz_uint n = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < n; ++i) {
        mz_zip_archive_file_stat st;
        REQUIRE(mz_zip_reader_file_stat(&zip, i, &st));
        names.emplace_back(st.m_filename);
    }
    close_zip_reader(&zip);
    return names;
}

} // namespace

// An object's name went into the name of its file in the package as it was, so a '/' in it made a folder there, and
// "../" climbed out of 3D/Objects. The name is now made fit for a file name; the object keeps its own.
TEST_CASE("An object's name with a slash makes no folder in the project 3MF", "[3mf][Regression]")
{
    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string test_file = (tmp_root / "object_name_with_slash.3mf").string();

    const std::string name = "../parts/bracket\\left";
    Model             src_model;
    ModelObject      *src_object = src_model.add_object();
    src_object->name             = name;
    src_object->add_volume(make_cube(10., 10., 10.))->name = "cube";
    src_object->add_instance();
    src_object->ensure_on_bed();
    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();

    StoreParams store_params;
    store_params.path     = test_file;
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary | SaveStrategy::SplitModel;
    INFO(store_params.error);
    REQUIRE(store_bbs_3mf(store_params));

    size_t object_files = 0;
    for (const std::string &entry : zip_entry_names(test_file)) {
        INFO(entry);
        // No step up or back in the path, and no other separator.
        std::vector<std::string> parts;
        boost::split(parts, entry, boost::is_any_of("/"));
        for (const std::string &part : parts)
            CHECK((part != ".." && part != "."));
        CHECK(entry.find('\\') == std::string::npos);
        if (boost::starts_with(entry, "3D/Objects/")) {
            ++object_files;
            // Straight in 3D/Objects, no folder of its own.
            CHECK(entry.find('/', std::string("3D/Objects/").size()) == std::string::npos);
        }
    }
    CHECK(object_files == 1);

    Model                     dst_model;
    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ForwardCompatibilitySubstitutionRule::EnableSilent};
    PlateDataPtrs             plate_data;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool loaded = load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets, &is_bbl_3mf,
                                     &file_version, nullptr,
                                     LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances |
                                         LoadStrategy::Silence);
    release_PlateData_list(plate_data);
    boost::system::error_code ec;
    boost::filesystem::remove(test_file, ec);
    REQUIRE(loaded);
    REQUIRE(dst_model.objects.size() == 1);
    CHECK(dst_model.objects.front()->name == name);
    CHECK(dst_model.objects.front()->volumes.size() == 1);
    CHECK(dst_model.objects.front()->volumes.front()->mesh().its.indices.size() == 12);
}

// The small plate thumbnail is the picture shrunk to 128 x 128 by averaging blocks of it. Its pixel index swapped
// the block's width and height, which comes out right only for a square picture: of a 512 x 256 picture, the top
// half of the small one was left empty and the rows of the other half wrapped. (Its write was also checked with the
// big picture's freed pointer where its own was meant.)
TEST_CASE("The small plate thumbnail of a picture wider than tall is the picture shrunk", "[3mf][thumbnail][Regression]")
{
    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string test_file = (tmp_root / "small_thumbnail_wide.3mf").string();

    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "cube";
    object->add_volume(make_cube(10., 10., 10.))->name = "cube";
    object->add_instance();
    object->ensure_on_bed();
    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();

    // 512 x 256: red in the left half, green in the bottom half of the rows, opaque.
    ThumbnailData picture;
    picture.set(512, 256);
    for (unsigned int y = 0; y < 256; ++y)
        for (unsigned int x = 0; x < 512; ++x) {
            unsigned char *px = &picture.pixels[4 * (y * 512 + x)];
            px[0] = x < 256 ? 255 : 0;
            px[1] = y < 128 ? 255 : 0;
            px[2] = 0;
            px[3] = 255;
        }
    PlateData plate;
    plate.plate_index = 0;
    StoreParams sp;
    sp.path            = test_file;
    sp.model           = &model;
    sp.config          = &store_config;
    sp.plate_data_list = {&plate};
    sp.thumbnail_data  = {&picture};
    sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(sp));

    const std::string big   = extract_zip_entry(test_file, "Metadata/plate_1.png");
    const std::string small_png = extract_zip_entry(test_file, "Metadata/plate_1_small.png");
    boost::system::error_code ec;
    boost::filesystem::remove(test_file, ec);
    REQUIRE_FALSE(big.empty());
    REQUIRE_FALSE(small_png.empty());
    png::ImageColorscale big_img, small_img;
    REQUIRE(png::decode_colored_png(png::ReadBuf{big.data(), big.size()}, big_img));
    REQUIRE(png::decode_colored_png(png::ReadBuf{small_png.data(), small_png.size()}, small_img));
    REQUIRE(big_img.cols == 512);
    REQUIRE(big_img.rows == 256);
    REQUIRE(small_img.cols == 128);
    REQUIRE(small_img.rows == 128);
    const size_t bb = size_t(big_img.bytes_per_pixel), sb = size_t(small_img.bytes_per_pixel);
    REQUIRE(bb >= 3);
    REQUIRE(sb >= 3);

    // Each small pixel is the mean of its 4 x 2 block of the big picture as it is in the file (the rows are written
    // bottom up, both alike).
    size_t wrong = 0;
    for (size_t r = 0; r < 128; ++r)
        for (size_t c = 0; c < 128; ++c)
            for (size_t ch = 0; ch < 3; ++ch) {
                int sum = 0;
                for (size_t m = 0; m < 2; ++m)
                    for (size_t n = 0; n < 4; ++n)
                        sum += big_img.buf[((2 * r + m) * 512 + 4 * c + n) * bb + ch];
                if (std::abs(int(small_img.buf[(r * 128 + c) * sb + ch]) - sum / 8) > 1)
                    ++wrong;
            }
    INFO(wrong << " of " << 128 * 128 * 3 << " colour values of the small thumbnail are not the mean of their block");
    CHECK(wrong == 0);
}

// Orca #17457: the plate override of the skirt start point was not written to the project.
TEST_CASE("BBS 3MF round-trips a plate's skirt start angle", "[3mf][Regression]")
{
    Model src_model;
    ModelObject *src_object = src_model.add_object();
    src_object->name = "cube";
    src_object->add_volume(make_cube(10., 10., 10.))->name = "cube";
    src_object->add_instance();
    src_object->ensure_on_bed();
    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string test_file = (tmp_root / "plate_skirt_start_angle.3mf").string();

    PlateData *src_plate = new PlateData();
    src_plate->plate_index = 0;
    src_plate->config.set_key_value("skirt_start_angle", new ConfigOptionFloat(12.5));

    StoreParams store_params;
    store_params.path     = test_file.c_str();
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    store_params.plate_data_list.push_back(src_plate);
    const bool stored = store_bbs_3mf(store_params);
    release_PlateData_list(store_params.plate_data_list);

    Model                     dst_model;
    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset*>      project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool loaded = stored && load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets,
                                               &is_bbl_3mf, &file_version, nullptr,
                                               LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence);
    const bool   has_plate = !plate_data.empty();
    const auto  *angle_opt = has_plate ? plate_data.front()->config.option<ConfigOptionFloat>("skirt_start_angle") : nullptr;
    const bool   has_angle = angle_opt != nullptr;
    const double angle     = has_angle ? angle_opt->value : 0.;
    release_PlateData_list(plate_data);
    for (Preset *preset : project_presets)
        delete preset;
    boost::filesystem::remove(test_file);

    REQUIRE(stored);
    REQUIRE(loaded);
    REQUIRE(has_plate);
    REQUIRE(has_angle);
    REQUIRE(angle == Approx(12.5).margin(1e-6));
}

// ---------------------------------------------------------------------------------------------
// Per-object Auto-Drop (Orca #11801 / #15465 / #16633; tests/design_per_object_auto_drop.md)

// Stores a one-plate project holding one 10 mm cube per entry of `auto_drops`, each lifted by `lift` mm.
static void store_auto_drop_project(const std::string &path, const std::vector<bool> &auto_drops, double lift = 0.)
{
    prepare_3mf_temp_dir();
    Model model;
    for (size_t i = 0; i < auto_drops.size(); ++i) {
        ModelObject *object = model.add_object();
        object->name        = "cube_" + std::to_string(i);
        object->add_volume(make_cube(10., 10., 10.))->name = object->name;
        object->add_instance()->set_offset(Vec3d(20. * double(i), 0., lift));
        object->auto_drop = auto_drops[i];
    }
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    PlateData          plate;
    plate.plate_index = 0;
    StoreParams        sp;
    sp.path            = path.c_str();
    sp.model           = &model;
    sp.config          = &cfg;
    sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    sp.plate_data_list.push_back(&plate);
    REQUIRE(store_bbs_3mf(sp));
}

TEST_CASE("Auto-Drop: a project in the Orca 2.4.x layout keeps auto drop off from its build item", "[3mf][AutoDrop][Regression]")
{
    // Orca #16633: 2.4.0-2.4.2 wrote auto_drop on the build item and left it off the object.
    const std::string path    = make_temp_3mf_path("auto_drop_legacy_item.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_auto_drop_project(path, {false});
    REQUIRE(replace_in_3mf_entry(path, "model_settings.config", " auto_drop=\"0\"", ""));
    REQUIRE(replace_in_3mf_entry(path, "3dmodel.model", "printable=\"1\"/>", "printable=\"1\" auto_drop=\"0\"/>"));

    Model model;
    REQUIRE(load_project(path, model));
    REQUIRE(model.objects.size() == 1);
    CHECK_FALSE(model.objects.front()->auto_drop);
}

TEST_CASE("Auto-Drop: the flag round-trips and is written only when off", "[3mf][AutoDrop]")
{
    const std::string path    = make_temp_3mf_path("auto_drop_round_trip.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_auto_drop_project(path, {true, false}, 5.);

    // D4: the attribute is written for the object that has it off, and only for that one.
    const std::string settings = extract_zip_entry(path, "Metadata/model_settings.config");
    REQUIRE_FALSE(settings.empty());
    size_t count = 0;
    for (size_t pos = settings.find("auto_drop="); pos != std::string::npos; pos = settings.find("auto_drop=", pos + 1))
        ++count;
    CHECK(count == 1);
    CHECK(settings.find("auto_drop=\"0\"") != std::string::npos);
    CHECK(settings.find("auto_drop=\"1\"") == std::string::npos);
    // Never on the build items, which Orca 2.4.0-2.4.2 used.
    CHECK(extract_zip_entry(path, "3D/3dmodel.model").find("auto_drop") == std::string::npos);

    Model model;
    REQUIRE(load_project(path, model));
    REQUIRE(model.objects.size() == 2);
    CHECK(model.objects[0]->auto_drop);
    CHECK_FALSE(model.objects[1]->auto_drop);
    // The loader itself moves nothing: the lifted cubes keep their Z.
    CHECK_THAT(model.objects[1]->instance_bounding_box(0).min.z(), Catch::Matchers::WithinAbs(5., 1e-6));
}

TEST_CASE("Auto-Drop: a project with every flag on has no auto_drop attribute", "[3mf][AutoDrop]")
{
    const std::string path    = make_temp_3mf_path("auto_drop_all_on.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_auto_drop_project(path, {true, true});
    CHECK(extract_zip_entry(path, "Metadata/model_settings.config").find("auto_drop") == std::string::npos);

    Model model;
    REQUIRE(load_project(path, model));
    REQUIRE(model.objects.size() == 2);
    CHECK(model.objects[0]->auto_drop);
    CHECK(model.objects[1]->auto_drop);
}

TEST_CASE("Auto-Drop: Orca's always-written auto_drop=\"1\" reads as on, \"0\" as off", "[3mf][AutoDrop]")
{
    const std::string path    = make_temp_3mf_path("auto_drop_orca_layout.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_auto_drop_project(path, {false, false});
    // Orca writes the attribute on every object; make the first one an explicit "1".
    REQUIRE(replace_in_3mf_entry(path, "model_settings.config", " auto_drop=\"0\"", " auto_drop=\"1\""));

    Model model;
    REQUIRE(load_project(path, model));
    REQUIRE(model.objects.size() == 2);
    CHECK(model.objects[0]->auto_drop);
    CHECK_FALSE(model.objects[1]->auto_drop);
}

// Loads `path` like load_project(), plus LoadStrategy::AutoDropKeepFloating when `keep_floating`.
static bool load_project_auto_drop(const std::string &path, Model &model, bool keep_floating)
{
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ForwardCompatibilitySubstitutionRule::Enable};
    PlateDataPtrs             plates;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence;
    if (keep_floating)
        strategy = strategy | LoadStrategy::AutoDropKeepFloating;
    const bool loaded = load_bbs_3mf(path.c_str(), &config, &ctxt, &model, &plates, &project_presets, &is_bbl_3mf, &file_version,
                                     nullptr, strategy, nullptr, 0, nullptr);
    release_PlateData_list(plates);
    for (Preset *preset : project_presets)
        delete preset;
    return loaded;
}

TEST_CASE("Auto-Drop: a project without the attribute keeps floating objects when the import preference is off (D8)", "[3mf][AutoDrop]")
{
    // A 2.4.9.9 project: no auto_drop anywhere, one cube on the bed and one floating 5 mm up.
    const std::string path    = make_temp_3mf_path("auto_drop_migration.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    prepare_3mf_temp_dir();
    {
        Model model;
        for (int i = 0; i < 2; ++i) {
            ModelObject *object = model.add_object();
            object->name        = "cube_" + std::to_string(i);
            object->add_volume(make_cube(10., 10., 10.));
            object->add_instance()->set_offset(Vec3d(20. * i, 0., 5. * i));
        }
        DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
        PlateData          plate;
        plate.plate_index = 0;
        StoreParams sp;
        sp.path     = path.c_str();
        sp.model    = &model;
        sp.config   = &cfg;
        sp.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
        sp.plate_data_list.push_back(&plate);
        REQUIRE(store_bbs_3mf(sp));
    }
    REQUIRE(extract_zip_entry(path, "Metadata/model_settings.config").find("auto_drop") == std::string::npos);

    SECTION("preference on: both on")
    {
        Model model;
        REQUIRE(load_project_auto_drop(path, model, false));
        REQUIRE(model.objects.size() == 2);
        CHECK(model.objects[0]->auto_drop);
        CHECK(model.objects[1]->auto_drop);
    }
    SECTION("preference off: the floating one reads as off, the one on the bed stays on")
    {
        Model model;
        REQUIRE(load_project_auto_drop(path, model, true));
        REQUIRE(model.objects.size() == 2);
        CHECK(model.objects[0]->auto_drop);
        CHECK_FALSE(model.objects[1]->auto_drop);
        CHECK_THAT(model.objects[1]->instance_bounding_box(0).min.z(), Catch::Matchers::WithinAbs(5., 1e-6));
    }
    SECTION("a stored auto_drop=\"1\" (Orca) on a floating object is not migrated")
    {
        // The second <object> of model_settings.config is the floating cube.
        REQUIRE(rewrite_3mf_entries(path, [](std::string &name, std::string &data) {
            if (!boost::algorithm::ends_with(name, "model_settings.config"))
                return false;
            const size_t first  = data.find("<object id=");
            const size_t second = first == std::string::npos ? first : data.find("<object id=", first + 1);
            if (second == std::string::npos)
                return false;
            data.insert(second + 8, "auto_drop=\"1\" ");
            return true;
        }));
        Model model;
        REQUIRE(load_project_auto_drop(path, model, true));
        REQUIRE(model.objects.size() == 2);
        CHECK(model.objects[1]->auto_drop);
    }
}


// OpenSCAD (lazy union, "color" 3MF material type) writes one m:colorgroup holding every color,
// leaves the object pindex at 0 ("Default") and sets the real color per triangle with p1.
TEST_CASE("OpenSCAD colorgroup colors map to filaments on import", "[3mf]")
{
    Model                     model;
    DynamicPrintConfig        config;
    ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::Enable};
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    const std::string         path = std::string(TEST_DATA_DIR) + "/test_3mf/openscad_colorgroup.3mf";
    REQUIRE(load_bbs_3mf(path.c_str(), &config, &substitutions, &model, &plates, &presets, &is_bbl, &version, nullptr,
                         LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances));
    release_PlateData_list(plates);
    for (Preset *preset : presets)
        delete preset;

    REQUIRE(model.objects.size() == 3);
    std::map<std::string, int> extruder_by_name;
    for (const ModelObject *obj : model.objects) {
        const ConfigOption *opt = obj->config.get().option("extruder");
        extruder_by_name[obj->name] = opt ? opt->getInt() : 0;
    }
    // red, blue, red; the unused "Default" color does not take filament 1
    CHECK(extruder_by_name["OpenSCAD Model 1"] == 1);
    CHECK(extruder_by_name["OpenSCAD Model 2"] == 2);
    CHECK(extruder_by_name["OpenSCAD Model 3"] == 1);
}

// Triangles that mix p1 and no p1 must not depend on their order: both objects fall back to pindex (blue).
TEST_CASE("Mixed per-triangle p1 paints the p1 triangles over the pindex color on import", "[3mf]")
{
    Model                     model;
    DynamicPrintConfig        config;
    ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::Enable};
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    const std::string         path = std::string(TEST_DATA_DIR) + "/test_3mf/openscad_mixed_p1.3mf";
    REQUIRE(load_bbs_3mf(path.c_str(), &config, &substitutions, &model, &plates, &presets, &is_bbl, &version, nullptr,
                         LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances));
    release_PlateData_list(plates);
    for (Preset *preset : presets)
        delete preset;

    REQUIRE(model.objects.size() == 2);
    std::map<std::string, int>         extruder_by_name;
    std::map<std::string, std::string> painted_by_name;
    for (const ModelObject *obj : model.objects) {
        const ConfigOption *opt = obj->config.get().option("extruder");
        extruder_by_name[obj->name] = opt ? opt->getInt() : 0;
        REQUIRE(obj->volumes.size() == 1);
        const ModelVolume *v = obj->volumes.front();
        for (int i = 0; i < int(v->mesh().its.indices.size()); ++i)
            if (std::string s = v->mmu_segmentation_facets.get_triangle_as_string(i); !s.empty())
                painted_by_name[obj->name] += std::to_string(i) + ":" + s + " ";
    }
    // Each object is blue (pindex 2) with one red triangle (p1 1), in either triangle order. Red comes first in the
    // colorgroup, so red is filament 1 and blue filament 2: the objects take 2 and the red triangle is painted 1 ("4").
    // Checking the value, not just equality, also fails when neither object gets an extruder (both 0).
    CHECK(extruder_by_name["p1 first"] == 2);
    CHECK(extruder_by_name["p1 last"] == 2);
    CHECK(painted_by_name["p1 first"] == "0:4 ");
    CHECK(painted_by_name["p1 last"].size() > 0);
    CHECK(painted_by_name["p1 last"].find(":4 ") != std::string::npos);
    CHECK(std::count(painted_by_name["p1 last"].begin(), painted_by_name["p1 last"].end(), ':') == 1);
}

// Filaments past 17 need TriangleSelector's continuation nibbles (18 = "0FC"); they used to be dropped silently.
// openscad_p1_20_colors.3mf: one prism on color 0, side j (1..19) has its first triangle (index 2j) in color j.
TEST_CASE("Per-triangle p1 past filament 17 paints with continuation nibbles on 3mf import", "[3mf]")
{
    Model                     model;
    DynamicPrintConfig        config;
    ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::Enable};
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl = false;
    Semver                    version;
    const std::string         path = std::string(TEST_DATA_DIR) + "/test_3mf/openscad_p1_20_colors.3mf";
    REQUIRE(load_bbs_3mf(path.c_str(), &config, &substitutions, &model, &plates, &presets, &is_bbl, &version, nullptr,
                         LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances));
    release_PlateData_list(plates);
    for (Preset *preset : presets)
        delete preset;

    REQUIRE(model.objects.size() == 1);
    const ModelObject *obj = model.objects.front();
    const ConfigOption *opt = obj->config.get().option("extruder");
    CHECK((opt ? opt->getInt() : 0) == 1);
    REQUIRE(obj->volumes.size() == 1);
    const FacetsAnnotation &paint = obj->volumes.front()->mmu_segmentation_facets;
    const std::map<int, std::string> expected{{2, "8"},    {4, "0C"},   {6, "1C"},   {30, "DC"},  {32, "EC"},
                                              {34, "0FC"}, {36, "1FC"}, {38, "2FC"}};
    for (const auto &kv : expected)
        CHECK(paint.get_triangle_as_string(kv.first) == kv.second);
    int painted = 0;
    for (int i = 0; i < 80; ++i)
        painted += !paint.get_triangle_as_string(i).empty();
    CHECK(painted == 19);
}

// ---------------------------------------------------------------------------------------------
// A 3MF of another program (no Application line of ours or Bambu Studio's): every further build item of an object
// becomes an object of its own. Those copies were made before the settings and colors were read and kept the geometry only.

// Makes the 3MF at `path` one of another program.
static bool remove_application_line(const std::string &path)
{
    return rewrite_3mf_entries(path, [](std::string &name, std::string &data) {
        if (!boost::algorithm::ends_with(name, "3dmodel.model"))
            return false;
        const size_t beg = data.find("<metadata name=\"Application\">");
        if (beg == std::string::npos)
            return false;
        const std::string end_tag = "</metadata>";
        const size_t      end     = data.find(end_tag, beg);
        if (end == std::string::npos)
            return false;
        data.erase(beg, end + end_tag.size() - beg);
        return true;
    });
}

// What an object carries besides its placement on the bed.
struct LoadedObject
{
    std::string                                                       name;
    std::string                                                       settings;
    std::string                                                       parts;
    std::string                                                       ranges;
    size_t                                                            brim_points{0};
    std::vector<double>                                               layer_heights;
    bool                                                              auto_drop{true};
    bool                                                              is_cut{false};
    size_t                                                            cut_check_sum{0};
    size_t                                                            cut_connectors{0};
    bool operator==(const LoadedObject &r) const
    {
        return name == r.name && settings == r.settings && parts == r.parts && ranges == r.ranges && brim_points == r.brim_points &&
               layer_heights == r.layer_heights && auto_drop == r.auto_drop && is_cut == r.is_cut && cut_check_sum == r.cut_check_sum &&
               cut_connectors == r.cut_connectors;
    }
};

static std::string settings_text(const ModelConfig &config)
{
    std::string out;
    for (const std::string &key : config.keys())
        if (key != "extruder" || config.opt_int(key) != 0) // Model::add_object() gives a copy extruder 0, that is none
            out += key + "=" + config.opt_serialize(key) + ";";
    return out;
}

static LoadedObject describe(const ModelObject &object)
{
    LoadedObject out;
    out.name     = object.name;
    out.settings = settings_text(object.config);
    for (const ModelVolume *v : object.volumes) {
        out.parts += v->name + "|" + ModelVolume::type_to_string(v->type()) + "|" + settings_text(v->config) + "|facets " +
                     std::to_string(v->mesh().its.indices.size()) + "|connector " + std::to_string(int(v->cut_info.connector_type)) + "|";
        for (const FacetsAnnotation *paint : { &v->supported_facets, &v->seam_facets, &v->mmu_segmentation_facets, &v->fuzzy_skin_facets })
            for (int i = 0; i < int(v->mesh().its.indices.size()); ++i)
                if (const std::string s = paint->get_triangle_as_string(i); !s.empty())
                    out.parts += std::to_string(i) + ":" + s + " ";
        const Vec3d offset = v->get_offset();
        out.parts += "|" + std::to_string(offset.x()) + "," + std::to_string(offset.y()) + "," + std::to_string(offset.z()) + "\n";
    }
    for (const auto &range : object.layer_config_ranges)
        out.ranges += std::to_string(range.first.first) + "-" + std::to_string(range.first.second) + " " + settings_text(range.second) + "\n";
    out.brim_points    = object.brim_points.size();
    out.layer_heights  = object.layer_height_profile.get();
    out.auto_drop      = object.auto_drop;
    out.is_cut         = object.is_cut();
    out.cut_check_sum  = object.cut_id.check_sum();
    out.cut_connectors = object.cut_id.connectors_cnt();
    return out;
}

// One object on the bed three times, with everything a copy could lose.
static void store_object_with_three_instances(const std::string &path)
{
    prepare_3mf_temp_dir();
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "bracket";
    object->config.set_key_value("extruder", new ConfigOptionInt(2));
    object->config.set_key_value("wall_loops", new ConfigOptionInt(5));
    ModelVolume *body = object->add_volume(make_cube(20., 20., 4.));
    body->name        = "body";
    ModelVolume *half = object->add_volume(make_cube(10., 20., 4.));
    half->name        = "half";
    half->set_offset(Vec3d(25., 0., 0.));
    half->config.set_key_value("extruder", new ConfigOptionInt(3));
    ModelVolume *hole = object->add_volume(make_cube(8., 8., 4.), ModelVolumeType::NEGATIVE_VOLUME);
    hole->name        = "hole";
    hole->set_offset(Vec3d(6., 6., 0.));
    ModelVolume *dense = object->add_volume(make_cube(5., 5., 4.), ModelVolumeType::PARAMETER_MODIFIER);
    dense->name        = "dense";
    dense->config.set_key_value("sparse_infill_density", new ConfigOptionPercent(80.));
    ModelVolume *enforcer = object->add_volume(make_cube(3., 3., 4.), ModelVolumeType::SUPPORT_ENFORCER);
    enforcer->name        = "enforcer";

    const std::vector<std::pair<FacetsAnnotation *, EnforcerBlockerType>> paints{
        { &body->mmu_segmentation_facets, EnforcerBlockerType::Extruder3 },
        { &body->supported_facets, EnforcerBlockerType::ENFORCER },
        { &body->seam_facets, EnforcerBlockerType::BLOCKER },
        { &body->fuzzy_skin_facets, EnforcerBlockerType::FUZZY_SKIN },
    };
    for (size_t i = 0; i < paints.size(); ++i) {
        TriangleSelector selector(body->mesh());
        selector.set_facet(int(i) * 2, paints[i].second);
        REQUIRE(paints[i].first->set(selector));
    }

    DynamicPrintConfig range;
    range.set_key_value("layer_height", new ConfigOptionFloat(0.12));
    range.set_key_value("sparse_infill_density", new ConfigOptionPercent(50.));
    object->layer_config_ranges[{ 0., 2. }].assign_config(range);
    object->brim_points.emplace_back(Vec3f(1.f, 2.f, 0.f), 3.f);
    object->layer_height_profile.set({ 0., 0.2, 2., 0.1, 4., 0.2 });
    object->cut_id = CutObjectBase(ObjectID(7), 2, 1);
    half->cut_info = ModelVolume::CutInfo(CutConnectorType::Dowel, 0.1f, 0.2f, true);

    for (int i = 0; i < 3; ++i) {
        ModelInstance *instance = object->add_instance();
        instance->set_offset(Vec3d(50. + 60. * i, 100., 3.));
        instance->set_rotation(Vec3d(0., 0., 0.3 * i));
        instance->printable = i != 1;
    }

    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    // Loading resets the filaments that the project does not have.
    cfg.option<ConfigOptionStrings>("filament_colour")->values = {"#E01919", "#19B23F", "#1943E0"};
    PlateData          plate;
    plate.plate_index = 0;
    StoreParams sp;
    sp.path     = path.c_str();
    sp.model    = &model;
    sp.config   = &cfg;
    sp.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    sp.plate_data_list.push_back(&plate);
    REQUIRE(store_bbs_3mf(sp));
}

TEST_CASE("Every copy of an object in another program's 3MF keeps the object's settings, parts and paint", "[3mf][Regression]")
{
    const std::string path    = make_temp_3mf_path("foreign_copies.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    store_object_with_three_instances(path);

    // Our own file is the control: the three copies stay instances of one object.
    Model own;
    REQUIRE(load_project(path, own));
    REQUIRE(own.objects.size() == 1);
    REQUIRE(own.objects.front()->instances.size() == 3);
    const LoadedObject expected = describe(*own.objects.front());
    // The control carries what the copies are checked for.
    CHECK(expected.name == "bracket");
    CHECK(expected.settings.find("extruder=2;") != std::string::npos);
    CHECK(expected.settings.find("wall_loops=5;") != std::string::npos);
    CHECK(expected.ranges.find("layer_height=0.12;") != std::string::npos);
    CHECK(expected.brim_points == 1);
    CHECK(expected.layer_heights.size() == 6);
    CHECK(expected.is_cut);
    REQUIRE(own.objects.front()->volumes.size() == 5);
    CHECK(own.objects.front()->volumes[2]->type() == ModelVolumeType::NEGATIVE_VOLUME);
    CHECK(own.objects.front()->volumes[3]->type() == ModelVolumeType::PARAMETER_MODIFIER);
    CHECK(own.objects.front()->volumes[4]->type() == ModelVolumeType::SUPPORT_ENFORCER);
    CHECK(own.objects.front()->volumes[0]->mmu_segmentation_facets.get_triangle_as_string(0) == "0C");
    CHECK_FALSE(own.objects.front()->volumes[0]->supported_facets.empty());
    CHECK_FALSE(own.objects.front()->volumes[0]->seam_facets.empty());
    CHECK_FALSE(own.objects.front()->volumes[0]->fuzzy_skin_facets.empty());

    REQUIRE(remove_application_line(path));
    for (const bool keep_floating : { false, true }) {
        DYNAMIC_SECTION((keep_floating ? "floating objects keep their Z" : "auto drop on")) {
            Model foreign;
            REQUIRE(load_project_auto_drop(path, foreign, keep_floating));
            REQUIRE(foreign.objects.size() == 3);
            std::set<size_t> ids;
            size_t           id_count = 0;
            for (size_t i = 0; i < foreign.objects.size(); ++i) {
                CAPTURE(i);
                const ModelObject *object = foreign.objects[i];
                REQUIRE(object->instances.size() == 1);
                LoadedObject got = describe(*object);
                // The object floats 3 mm up, so every copy of it keeps its height when that is asked for.
                CHECK(got.auto_drop == !keep_floating);
                got.auto_drop = expected.auto_drop;
                CHECK(got.name == expected.name);
                CHECK(got.settings == expected.settings);
                CHECK(got.parts == expected.parts);
                CHECK(got.ranges == expected.ranges);
                CHECK(got == expected);

                // The first object keeps the first place, the further ones come last place first.
                const ModelInstance *place = own.objects.front()->instances[i == 0 ? 0 : foreign.objects.size() - i];
                CHECK(object->instances.front()->get_matrix().isApprox(place->get_matrix(), 1e-6));
                CHECK(object->instances.front()->printable == place->printable);
                CHECK(object->instances.front()->get_object() == object);

                ids.insert(object->id().id);
                ids.insert(object->instances.front()->id().id);
                ids.insert(object->config.id().id);
                id_count += 3;
                for (const ModelVolume *v : object->volumes) {
                    CHECK(v->get_object() == object);
                    ids.insert(v->id().id);
                    ids.insert(v->mmu_segmentation_facets.id().id);
                    id_count += 2;
                }
            }
            CHECK(ids.size() == id_count);
        }
    }
}

// Writes a 3MF as another program would: only the standard's own parts, no settings.
static void write_plain_3mf(const std::string &path, const std::string &resources, const std::string &items)
{
    const std::string model =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<model unit=\"millimeter\" xmlns=\"http://schemas.microsoft.com/3dmanufacturing/core/2015/02\" "
        "xmlns:m=\"http://schemas.microsoft.com/3dmanufacturing/material/2015/02\"><resources>" + resources + "</resources><build>" + items +
        "</build></model>";
    const std::string types =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
        "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
        "<Default Extension=\"model\" ContentType=\"application/vnd.ms-package.3dmanufacturing-3dmodel+xml\"/></Types>";
    const std::string rels =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
        "<Relationship Target=\"/3D/3dmodel.model\" Id=\"rel0\" Type=\"http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel\"/></Relationships>";
    Zipper out(path);
    out.add_entry("[Content_Types].xml", types.data(), types.size());
    out.add_entry("_rels/.rels", rels.data(), rels.size());
    out.add_entry("3D/3dmodel.model", model.data(), model.size());
    out.finalize();
}

// A box from `min` to `max` as a <mesh>; the triangle `colored` gets p1 = `p1`.
static std::string box_mesh_xml(const Vec3d &min, const Vec3d &max, int colored = -1, int p1 = 0)
{
    std::string out = "<mesh><vertices>";
    for (int i = 0; i < 8; ++i) {
        const bool far_x = i % 4 == 1 || i % 4 == 2, far_y = i % 4 >= 2, far_z = i >= 4;
        out += "<vertex x=\"" + std::to_string(far_x ? max.x() : min.x()) + "\" y=\"" + std::to_string(far_y ? max.y() : min.y()) +
               "\" z=\"" + std::to_string(far_z ? max.z() : min.z()) + "\"/>";
    }
    out += "</vertices><triangles>";
    const int faces[12][3] = { { 0, 2, 1 }, { 0, 3, 2 }, { 4, 5, 6 }, { 4, 6, 7 }, { 0, 1, 5 }, { 0, 5, 4 },
                               { 1, 2, 6 }, { 1, 6, 5 }, { 2, 3, 7 }, { 2, 7, 6 }, { 3, 0, 4 }, { 3, 4, 7 } };
    for (int i = 0; i < 12; ++i)
        out += "<triangle v1=\"" + std::to_string(faces[i][0]) + "\" v2=\"" + std::to_string(faces[i][1]) + "\" v3=\"" +
               std::to_string(faces[i][2]) + "\"" + (i == colored ? " pid=\"50\" p1=\"" + std::to_string(p1) + "\"" : std::string()) + "/>";
    return out + "</triangles></mesh>";
}

static std::string item_xml(int object_id, double x, double y)
{
    return "<item objectid=\"" + std::to_string(object_id) + "\" transform=\"1 0 0 0 1 0 0 0 1 " + std::to_string(x) + " " + std::to_string(y) + " 0\"/>";
}

TEST_CASE("Every copy of an object in a plain 3MF keeps the standard's colors", "[3mf][Regression]")
{
    const std::string path    = make_temp_3mf_path("foreign_colors.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    prepare_3mf_temp_dir();
    const Vec3d min(0., 0., 0.), max(20., 20., 4.);
    write_plain_3mf(path,
        "<m:colorgroup id=\"50\"><m:color color=\"#FFFFFF\"/><m:color color=\"#202020\"/></m:colorgroup>"
        "<object id=\"1\" type=\"model\" pid=\"50\" pindex=\"0\" name=\"white\">" + box_mesh_xml(min, max) + "</object>"
        "<object id=\"2\" type=\"model\" pid=\"50\" pindex=\"1\" name=\"black\">" + box_mesh_xml(min, max) + "</object>"
        "<object id=\"3\" type=\"model\" pid=\"50\" pindex=\"1\" name=\"spot\">" + box_mesh_xml(min, max, 2, 0) + "</object>",
        item_xml(1, 0., 0.) + item_xml(2, 30., 0.) + item_xml(2, 60., 0.) + item_xml(3, 0., 30.) + item_xml(3, 30., 30.) + item_xml(3, 60., 30.));

    Model model;
    REQUIRE(load_project(path, model));
    REQUIRE(model.objects.size() == 6);
    std::map<std::string, int> count;
    for (const ModelObject *object : model.objects) {
        CAPTURE(object->name);
        ++count[object->name];
        REQUIRE(object->instances.size() == 1);
        REQUIRE(object->volumes.size() == 1);
        // White is the first color, so filament 1; black is filament 2.
        CHECK(object->config.extruder() == (object->name == "white" ? 1 : 2));
        // The one white triangle of "spot" is painted filament 1.
        const FacetsAnnotation &paint = object->volumes.front()->mmu_segmentation_facets;
        for (int i = 0; i < 12; ++i)
            CHECK(paint.get_triangle_as_string(i) == (object->name == "spot" && i == 2 ? "4" : ""));
    }
    CHECK(count["white"] == 1);
    CHECK(count["black"] == 2);
    CHECK(count["spot"] == 3);
}

TEST_CASE("Copies of an assembly in a plain 3MF stay where the file puts them", "[3mf][Regression]")
{
    // The assembly uses one off-center mesh twice, and that mesh is on the bed once by itself too.
    const std::string path    = make_temp_3mf_path("foreign_assembly.3mf");
    const ScopeGuard  cleanup = remove_file_guard(path);
    prepare_3mf_temp_dir();
    write_plain_3mf(path,
        "<object id=\"1\" type=\"model\">" + box_mesh_xml(Vec3d(10., 0., 0.), Vec3d(12., 4., 1.)) + "</object>"
        "<object id=\"2\" type=\"model\"><components><component objectid=\"1\"/>"
        "<component objectid=\"1\" transform=\"0 1 0 -1 0 0 0 0 1 20 0 0\"/></components></object>",
        item_xml(2, 0., 0.) + item_xml(2, 0., 50.) + item_xml(1, 0., 100.) + item_xml(2, 0., 150.) + item_xml(1, 0., 200.));

    Model model;
    REQUIRE(load_project(path, model));
    REQUIRE(model.objects.size() == 5);
    std::vector<double> alone, assembled;
    for (const ModelObject *object : model.objects) {
        REQUIRE(object->instances.size() == 1);
        const BoundingBoxf3 box = object->instance_bounding_box(0);
        const double        y   = box.min.y();
        CAPTURE(object->volumes.size(), y);
        if (object->volumes.size() == 1) {
            alone.push_back(y);
            CHECK(box.min.x() == Approx(10.).margin(1e-5));
            CHECK(box.max.x() == Approx(12.).margin(1e-5));
            CHECK(box.max.y() == Approx(y + 4.).margin(1e-5));
        } else {
            REQUIRE(object->volumes.size() == 2);
            assembled.push_back(y);
            // The second use is turned by 90 degrees: x 10..12, y 0..4 becomes x 16..20, y 10..12.
            CHECK(box.min.x() == Approx(10.).margin(1e-5));
            CHECK(box.max.x() == Approx(20.).margin(1e-5));
            CHECK(box.max.y() == Approx(y + 12.).margin(1e-5));
        }
        CHECK(box.min.z() == Approx(0.).margin(1e-5));
        CHECK(box.max.z() == Approx(1.).margin(1e-5));
    }
    std::sort(alone.begin(), alone.end());
    std::sort(assembled.begin(), assembled.end());
    REQUIRE(alone.size() == 2);
    REQUIRE(assembled.size() == 3);
    for (size_t i = 0; i < alone.size(); ++i)
        CHECK(alone[i] == Approx(i == 0 ? 100. : 200.).margin(1e-5));
    for (size_t i = 0; i < assembled.size(); ++i)
        CHECK(assembled[i] == Approx(i == 0 ? 0. : i == 1 ? 50. : 150.).margin(1e-5));
}
