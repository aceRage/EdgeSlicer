// Low RAM mode PR 1 (tests/design_low_memory_slicing.md): the setting, its Auto rule, the thread cap and
// guard threshold formulas, the CLI override of the process-wide state, and the 3MF reader's lazy
// per-triangle attribute lists (the pre-slice memory spike fix).

#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include "libslic3r/Format/LazyFaceStrings.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/MemoryMode.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintBase.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem/operations.hpp>

#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;

namespace {
constexpr uint64_t MiB = 1024ULL * 1024;
constexpr uint64_t GiB = 1024ULL * MiB;
} // namespace

TEST_CASE("Memory mode keys parse and print", "[LowRam]")
{
    MemoryMode mode = MemoryMode::Normal;
    CHECK(parse_memory_mode("auto", mode));
    CHECK(mode == MemoryMode::Auto);
    CHECK(parse_memory_mode("Normal", mode));
    CHECK(mode == MemoryMode::Normal);
    CHECK(parse_memory_mode("low", mode));
    CHECK(mode == MemoryMode::Low);
    mode = MemoryMode::Auto;
    CHECK(parse_memory_mode("Low RAM", mode));
    CHECK(mode == MemoryMode::Low);
    CHECK(parse_memory_mode("low_ram", mode));
    CHECK_FALSE(parse_memory_mode("", mode));
    CHECK_FALSE(parse_memory_mode("high", mode));

    CHECK(std::string(memory_mode_key(MemoryMode::Auto)) == "auto");
    CHECK(std::string(memory_mode_key(MemoryMode::Normal)) == "normal");
    CHECK(std::string(memory_mode_key(MemoryMode::Low)) == "low");

    // The app_config value: empty (never set) and unknown values are Auto.
    CHECK(memory_mode_from_config_value("") == MemoryMode::Auto);
    CHECK(memory_mode_from_config_value("bogus") == MemoryMode::Auto);
    CHECK(memory_mode_from_config_value("low") == MemoryMode::Low);
    CHECK(memory_mode_from_config_value("normal") == MemoryMode::Normal);
}

TEST_CASE("Auto is Low RAM at 8 GB of RAM or less", "[LowRam]")
{
    // D2: an "8 GB" PC reports a little under 8 GiB to Windows; exactly 8 GiB still counts.
    CHECK(resolve_low_memory(MemoryMode::Auto, 4 * GiB));
    CHECK(resolve_low_memory(MemoryMode::Auto, 7 * GiB + 800 * MiB));
    CHECK(resolve_low_memory(MemoryMode::Auto, 8 * GiB));
    CHECK_FALSE(resolve_low_memory(MemoryMode::Auto, 8 * GiB + 1 * MiB));
    CHECK_FALSE(resolve_low_memory(MemoryMode::Auto, 16 * GiB - 300 * MiB));
    CHECK_FALSE(resolve_low_memory(MemoryMode::Auto, 64 * GiB));
    // RAM size unknown: stay Normal.
    CHECK_FALSE(resolve_low_memory(MemoryMode::Auto, 0));

    // Normal and Low RAM are what they say, whatever the RAM.
    CHECK(resolve_low_memory(MemoryMode::Low, 64 * GiB));
    CHECK(resolve_low_memory(MemoryMode::Low, 0));
    CHECK_FALSE(resolve_low_memory(MemoryMode::Normal, 4 * GiB));
}

TEST_CASE("Low RAM thread cap is max(2, min(cores, RAM GiB / 2)), RAM rounded to whole GiB", "[LowRam]")
{
    CHECK(low_ram_thread_cap(4, 8 * GiB) == 4);
    CHECK(low_ram_thread_cap(8, 8 * GiB) == 4);
    CHECK(low_ram_thread_cap(8, 8 * GiB - 300 * MiB) == 4); // an "8 GB" PC (7.7 GiB) rounds to 8 GiB
    CHECK(low_ram_thread_cap(8, 7 * GiB + 300 * MiB) == 3); // 7.3 GiB rounds to 7
    CHECK(low_ram_thread_cap(4, 4 * GiB) == 2);
    CHECK(low_ram_thread_cap(2, 2 * GiB) == 2);
    CHECK(low_ram_thread_cap(16, 6 * GiB) == 3);
    CHECK(low_ram_thread_cap(20, 64 * GiB) == 20);
    CHECK(low_ram_thread_cap(1, 1 * GiB) == 2);
    CHECK(low_ram_thread_cap(0, 8 * GiB) == 2); // unknown core count
}

TEST_CASE("Memory guard threshold: 512 MB, or max(512 MB, min(10 % of RAM, 1 GiB)) in Low RAM", "[LowRam][MemoryGuard]")
{
    const size_t def = PrintBase::MEM_GUARD_THRESHOLD;
    REQUIRE(def == 512 * MiB);
    REQUIRE(LOW_RAM_GUARD_CAP_BYTES == 1 * GiB);
    CHECK(memory_guard_threshold_for_mode(false, 8 * GiB, def) == def);
    CHECK(memory_guard_threshold_for_mode(false, 64 * GiB, def) == def);
    CHECK(memory_guard_threshold_for_mode(true, 8 * GiB, def) == 8 * GiB / 10);   // 819 MB (PR 1: 1.2 GB)
    CHECK(memory_guard_threshold_for_mode(true, 6 * GiB, def) == 6 * GiB / 10);   // 614 MB
    CHECK(memory_guard_threshold_for_mode(true, 16 * GiB, def) == 1 * GiB);       // capped (10 % = 1.6 GB)
    CHECK(memory_guard_threshold_for_mode(true, 64 * GiB, def) == 1 * GiB);       // capped (PR 1: 9.6 GB)
    CHECK(memory_guard_threshold_for_mode(true, 4 * GiB, def) == def);            // 10 % = 410 MB < 512 MB
    CHECK(memory_guard_threshold_for_mode(true, 2 * GiB, def) == def);
    CHECK(memory_guard_threshold_for_mode(true, 0, def) == def);
}

// Low RAM mode PR 3 (D7): the undo / redo budget.
TEST_CASE("Undo budget: min(10 % of RAM, 1 GiB), or min(5 % of RAM, 256 MiB) in Low RAM", "[LowRam][UndoRedo]")
{
    REQUIRE(NORMAL_UNDO_CAP_BYTES == 1 * GiB);
    REQUIRE(LOW_RAM_UNDO_CAP_BYTES == 256 * MiB);
    // Normal is the undo stack's own default, min(RAM / 10, 1 GiB) (UndoRedo.cpp StackImpl).
    CHECK(undo_memory_limit_for_mode(false, 4 * GiB) == 4 * GiB / 10);
    CHECK(undo_memory_limit_for_mode(false, 8 * GiB) == 8 * GiB / 10);
    CHECK(undo_memory_limit_for_mode(false, 16 * GiB) == 1 * GiB);
    CHECK(undo_memory_limit_for_mode(false, 64 * GiB) == 1 * GiB);
    // Low RAM: 5 %, capped at 256 MiB from about 5 GiB of RAM up.
    CHECK(undo_memory_limit_for_mode(true, 4 * GiB) == 4 * GiB / 20);   // 205 MB
    CHECK(undo_memory_limit_for_mode(true, 5 * GiB) == 256 * MiB);
    CHECK(undo_memory_limit_for_mode(true, 8 * GiB) == 256 * MiB);
    CHECK(undo_memory_limit_for_mode(true, 64 * GiB) == 256 * MiB);
    CHECK(undo_memory_limit_for_mode(true, 0) == 0);
    for (uint64_t ram : { 2 * GiB, 4 * GiB, 8 * GiB, 16 * GiB, 64 * GiB }) {
        INFO("RAM " << ram / MiB << " MiB");
        CHECK(undo_memory_limit_for_mode(true, ram) < undo_memory_limit_for_mode(false, ram));
    }

    // The config value read the way the GUI reads it (no process-wide state).
    CHECK(low_memory_mode_for_config_value("low"));
    CHECK_FALSE(low_memory_mode_for_config_value("normal"));
    CHECK(low_memory_mode_for_config_value("") == resolve_low_memory(MemoryMode::Auto, uint64_t(total_physical_memory())));
}

TEST_CASE("The CLI's --memory-mode and --max-slicing-threads set the process-wide state", "[LowRam]")
{
    // What CLI::setup() does with --memory-mode low / normal / auto.
    set_memory_mode(MemoryMode::Low);
    CHECK(memory_mode_setting() == MemoryMode::Low);
    CHECK(low_memory_mode());

    set_memory_mode(MemoryMode::Normal);
    CHECK(memory_mode_setting() == MemoryMode::Normal);
    CHECK_FALSE(low_memory_mode());
    CHECK(active_slicing_thread_cap() == 0);

    set_memory_mode(MemoryMode::Auto);
    CHECK(low_memory_mode() == resolve_low_memory(MemoryMode::Auto, total_physical_memory()));

    // Low RAM asks for the formula's cap only when it is below the core count.
    set_memory_mode(MemoryMode::Low);
    const unsigned int cap = active_slicing_thread_cap();
    if (cap > 0)
        CHECK(cap == low_ram_thread_cap(std::thread::hardware_concurrency(), total_physical_memory()));

    // --max-slicing-threads wins over the mode, Normal included.
    set_forced_slicing_thread_cap(2);
    set_memory_mode(MemoryMode::Normal);
    CHECK(forced_slicing_thread_cap() == 2);
    CHECK(active_slicing_thread_cap() == 2);
    set_forced_slicing_thread_cap(0);
    CHECK(active_slicing_thread_cap() == 0);

    set_memory_mode(MemoryMode::Auto);
}

TEST_CASE("LazyFaceStrings reads like the vector of every value pushed", "[LowRam][3mf]")
{
    LazyFaceStrings none;
    for (int i = 0; i < 1000; ++i)
        none.push_back(std::string());
    CHECK(none.size() == 1000);
    CHECK_FALSE(none.empty());
    CHECK_FALSE(none.has_values()); // nothing stored for 1000 empty values
    CHECK(none[0].empty());
    CHECK(none[999].empty());

    LazyFaceStrings some;
    std::vector<std::string> reference;
    for (int i = 0; i < 50; ++i) {
        std::string value = (i == 7 || i == 8 || i == 31) ? "4" + std::to_string(i) : std::string();
        reference.push_back(value);
        some.push_back(std::move(value));
    }
    REQUIRE(some.size() == reference.size());
    CHECK(some.has_values());
    for (size_t i = 0; i < reference.size(); ++i) {
        INFO("triangle " << i);
        CHECK(some[i] == reference[i]);
    }

    LazyFaceStrings moved = std::move(some);
    CHECK(moved.size() == reference.size());
    CHECK(moved[7] == reference[7]);
    CHECK(some.empty()); // like a moved-from vector
    CHECK(some.size() == 0);
    some = std::move(moved);
    CHECK(some.size() == reference.size());
    CHECK(moved.empty());

    some.clear();
    CHECK(some.empty());
    CHECK(some.size() == 0);
    CHECK_FALSE(some.has_values());

    // The very first triangle carries the first value (a fully painted object, a hand-written file).
    LazyFaceStrings first;
    first.push_back(std::string("8"));
    first.push_back(std::string());
    first.push_back(std::string("C"));
    REQUIRE(first.size() == 3);
    CHECK(first.has_values());
    CHECK(first[0] == "8");
    CHECK(first[1].empty());
    CHECK(first[2] == "C");

    LazyFaceStrings never;
    CHECK(never.empty());

    // set() after empty push_backs materializes storage (OpenSCAD p1 paint on import).
    LazyFaceStrings assign_later;
    for (int i = 0; i < 5; ++i)
        assign_later.push_back(std::string());
    CHECK_FALSE(assign_later.has_values());
    assign_later.set(2, "4");
    CHECK(assign_later.has_values());
    CHECK(assign_later[0].empty());
    CHECK(assign_later[2] == "4");
    CHECK(assign_later[4].empty());
}

TEST_CASE("A 3MF with paint on a few triangles and an unpainted object loads as before", "[LowRam][3mf]")
{
    // The reader now stores the per-triangle paint and attribute strings only once a triangle carries one.
    // The loaded meshes and paint must be what was saved: painted triangles after unpainted ones, an
    // object with no paint at all, and support / seam paint next to colour paint.
    Model src_model;
    TriangleMesh sphere = make_sphere(10., PI / 12.);
    ModelObject *painted = src_model.add_object();
    painted->name        = "painted";
    ModelVolume *pv      = painted->add_volume(sphere);
    pv->name             = "painted";
    painted->add_instance();
    painted->ensure_on_bed();
    const int tri_count = int(sphere.its.indices.size());
    REQUIRE(tri_count > 100);
    {
        TriangleSelector selector(sphere);
        selector.set_facet(0, EnforcerBlockerType(3)); // the first triangle too
        selector.set_facet(tri_count / 2, EnforcerBlockerType(2));
        selector.set_facet(tri_count / 2 + 1, EnforcerBlockerType(3));
        selector.set_facet(tri_count - 1, EnforcerBlockerType(2));
        REQUIRE(pv->mmu_segmentation_facets.set(selector));
    }
    {
        TriangleSelector selector(sphere);
        selector.set_facet(tri_count / 3, EnforcerBlockerType::ENFORCER);
        REQUIRE(pv->supported_facets.set(selector));
    }
    {
        TriangleSelector selector(sphere);
        selector.set_facet(10, EnforcerBlockerType::BLOCKER);
        REQUIRE(pv->seam_facets.set(selector));
    }

    ModelObject *plain = src_model.add_object();
    plain->name        = "plain";
    plain->add_volume(make_cube(10., 10., 10.))->name = "plain";
    plain->add_instance();
    plain->instances.front()->set_offset(Vec3d(30., 0., 0.));
    plain->ensure_on_bed();

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    // Both readers: the root model (one 3dmodel.model) and the sub-model one (3D/Objects/*.model, parsed in
    // parallel by ObjectImporter), which is what projects saved by the app use.
    for (bool split : { false, true }) {
        INFO((split ? "split model (3D/Objects)" : "root model"));
        const std::string test_file = (tmp_root / (split ? "lowram_lazy_paint_split.3mf" : "lowram_lazy_paint.3mf")).string();

        DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
        StoreParams        store_params;
        store_params.path     = test_file.c_str();
        store_params.model    = &src_model;
        store_params.config   = &store_config;
        store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
        if (split)
            store_params.strategy = store_params.strategy | SaveStrategy::SplitModel;
        const bool stored     = store_bbs_3mf(store_params);

        Model                     dst_model;
        DynamicPrintConfig        dst_config;
        ConfigSubstitutionContext ctxt{ForwardCompatibilitySubstitutionRule::EnableSilent};
        PlateDataPtrs             plate_data;
        std::vector<Preset *>     project_presets;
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
        REQUIRE(dst_model.objects.size() == 2);
        for (size_t obj_idx = 0; obj_idx < 2; ++obj_idx) {
            const ModelVolume *src = src_model.objects[obj_idx]->volumes.front();
            REQUIRE(dst_model.objects[obj_idx]->volumes.size() == 1);
            const ModelVolume *dst = dst_model.objects[obj_idx]->volumes.front();
            INFO("object " << src_model.objects[obj_idx]->name);
            const indexed_triangle_set &a = src->mesh().its;
            const indexed_triangle_set &b = dst->mesh().its;
            REQUIRE(a.indices.size() == b.indices.size());
            REQUIRE(a.vertices.size() == b.vertices.size());
            CHECK(a.indices == b.indices);
            bool vertices_match = true;
            for (size_t i = 0; i < a.vertices.size(); ++i)
                if ((a.vertices[i] - b.vertices[i]).norm() > 1e-4f)
                    vertices_match = false;
            CHECK(vertices_match);
            for (size_t i = 0; i < a.indices.size(); ++i) {
                INFO("triangle " << i);
                CHECK(dst->mmu_segmentation_facets.get_triangle_as_string(int(i)) == src->mmu_segmentation_facets.get_triangle_as_string(int(i)));
                CHECK(dst->supported_facets.get_triangle_as_string(int(i)) == src->supported_facets.get_triangle_as_string(int(i)));
                CHECK(dst->seam_facets.get_triangle_as_string(int(i)) == src->seam_facets.get_triangle_as_string(int(i)));
            }
            CHECK(dst->mmu_segmentation_facets.empty() == src->mmu_segmentation_facets.empty());
            CHECK(dst->supported_facets.empty() == src->supported_facets.empty());
            CHECK(dst->fuzzy_skin_facets.empty());
        }
        CHECK_FALSE(dst_model.objects[0]->volumes.front()->mmu_segmentation_facets.empty());
        CHECK(dst_model.objects[1]->volumes.front()->mmu_segmentation_facets.empty());
    }
}
