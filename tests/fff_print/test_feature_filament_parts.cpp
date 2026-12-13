// Filament for Features (wall_filament, outer_wall_filament, sparse_infill_filament, solid_infill_filament) set
// on an object with parts, and on a part (owner report 2026-12-12, fff_colorissue.3mf plate 5).
//
// A part's "extruder" (every part of a multi-part object carries one; a single part carries one in a session
// until the project is saved and reloaded) used to reset every feature filament its object had chosen, so
// walls / infill set on an assembly never reached the G-code, and changing them changed no region config,
// so nothing was invalidated either. Precedence now (keep_object_feature_filaments(), PrintObject.cpp):
// process < object "extruder" < object feature keys < part "extruder" for the features the object leaves
// unset < the part's own feature keys. Modifiers keep their "extruder" overriding everything below them.

#include <catch2/catch.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "test_data.hpp"

#include <edge_test_scratch.hpp>
#include <boost/filesystem.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

// Three filaments on one 0.4 nozzle, no tower.
DynamicPrintConfig three_filaments()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.set_deserialize_strict({
        { "nozzle_diameter", "0.4,0.4,0.4" },
        { "filament_diameter", "1.75,1.75,1.75" },
        { "single_extruder_multi_material", "1" },
        { "enable_prime_tower", "0" },
        { "enable_support", "0" },
        { "sparse_infill_density", "15%" },
        { "layer_height", "0.3" },
        { "initial_layer_print_height", "0.3" },
        { "top_shell_layers", "3" },
        { "bottom_shell_layers", "3" },
        { "wall_loops", "2" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "gcode_comments", "1" },
        { "wall_filament", "1" },
        { "sparse_infill_filament", "1" },
        { "solid_infill_filament", "1" },
    });
    return config;
}

// Per extruding XY move: the ";TYPE:" and the "T<n>" in force (-1 before the first tool change).
struct Move
{
    std::string type;
    int         tool;
};

std::vector<Move> moves_of(const std::string &gcode)
{
    std::vector<Move>  out;
    std::istringstream in(gcode);
    std::string        line, type;
    int                tool = -1;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(";TYPE:", 0) == 0)
            type = line.substr(6);
        else if (line.size() > 1 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1])))
            tool = std::atoi(line.c_str() + 1);
        else if (line.rfind("G1 ", 0) == 0 || line.rfind("G2 ", 0) == 0 || line.rfind("G3 ", 0) == 0) {
            const std::string body = line.substr(0, line.find(';'));
            const size_t      e    = body.find(" E");
            const bool        xy   = body.find(" X") != std::string::npos || body.find(" Y") != std::string::npos;
            if (xy && e != std::string::npos && std::atof(body.c_str() + e + 2) > 0.)
                out.push_back({ type, tool });
        }
    }
    return out;
}

// The 0-based tools a feature prints with; -1 (before any tool change) counts as T0.
std::set<int> tools_of(const std::vector<Move> &moves, const std::string &type)
{
    std::set<int> out;
    for (const Move &m : moves)
        if (m.type == type)
            out.insert(std::max(m.tool, 0));
    return out;
}

const std::string OUTER  = "Outer wall";
const std::string INNER  = "Inner wall";
const std::string SPARSE = "Sparse infill";

// One object of `parts` 20 mm cubes side by side, each a MODEL_PART, placed by init_print.
void make_object(Print &print, Model &model, const DynamicPrintConfig &config, int parts)
{
    init_print({ TestMesh::cube_20x20x20 }, print, model, config);
    ModelObject *object = model.objects.front();
    for (int i = 1; i < parts; ++ i) {
        ModelVolume *v = object->add_volume(TriangleMesh(its_make_cube(20., 20., 20.)));
        v->set_type(ModelVolumeType::MODEL_PART);
        // The first volume is centred on the object origin; put the next ones beside it.
        v->set_offset(object->volumes.front()->get_offset() + Vec3d(25. * i, 0., 0.));
        v->name = "part" + std::to_string(i + 1);
    }
    object->ensure_on_bed();
}

// The resolved region config of the region a part prints with (its region on the first layer range).
const PrintRegionConfig &part_region(const Print &print, size_t volume_idx)
{
    const PrintObject   *po     = print.objects().front();
    const ModelVolume   *volume = po->model_object()->volumes[volume_idx];
    const PrintRegion   *found  = nullptr;
    for (const auto &lr : po->shared_regions()->layer_ranges)
        for (const auto &vr : lr.volume_regions)
            if (vr.model_volume == volume && vr.parent == -1 && found == nullptr)
                found = vr.region;
    REQUIRE(found != nullptr);
    return found->config();
}

} // namespace

TEST_CASE("Object feature filaments reach every part of a multi-part object", "[FeatureFilamentParts][GCode]")
{
    DynamicPrintConfig config = three_filaments();
    Print print;
    Model model;
    make_object(print, model, config, 2);
    ModelObject *object = model.objects.front();
    // What the owner's Assembly carries: the object's filament, its feature filaments, and a filament on
    // every part (the parts here on two different filaments).
    object->config.set("extruder", 1);
    object->config.set("wall_filament", 2);
    object->config.set("sparse_infill_filament", 3);
    object->config.set("solid_infill_filament", 3);
    object->volumes[0]->config.set("extruder", 1);
    object->volumes[1]->config.set("extruder", 2);
    print.apply(model, config);

    for (size_t i = 0; i < 2; ++ i) {
        const PrintRegionConfig &rc = part_region(print, i);
        INFO("part " << i);
        CHECK(rc.wall_filament.value == 2);
        CHECK(rc.outer_wall_filament.value == 0);
        CHECK(rc.sparse_infill_filament.value == 3);
        CHECK(rc.solid_infill_filament.value == 3);
    }
    const auto moves = moves_of(Test::gcode(print));
    CHECK(tools_of(moves, OUTER) == std::set<int>{ 1 });
    CHECK(tools_of(moves, INNER) == std::set<int>{ 1 });
    CHECK(tools_of(moves, SPARSE) == std::set<int>{ 2 });
}

TEST_CASE("A part's filament fills the features its object leaves unset", "[FeatureFilamentParts]")
{
    DynamicPrintConfig config = three_filaments();
    Print print;
    Model model;
    make_object(print, model, config, 2);
    ModelObject *object = model.objects.front();
    object->config.set("extruder", 1);
    object->config.set("sparse_infill_filament", 3);
    object->config.set("outer_wall_filament", 3);
    object->volumes[0]->config.set("extruder", 1);
    object->volumes[1]->config.set("extruder", 2);
    print.apply(model, config);

    const PrintRegionConfig &a = part_region(print, 0);
    const PrintRegionConfig &b = part_region(print, 1);
    CHECK(a.wall_filament.value == 1);
    CHECK(b.wall_filament.value == 2);        // the part's own filament
    CHECK(b.solid_infill_filament.value == 2);
    CHECK(a.sparse_infill_filament.value == 3); // the object's choice
    CHECK(b.sparse_infill_filament.value == 3);
    CHECK(a.outer_wall_filament.value == 3);
    CHECK(b.outer_wall_filament.value == 3);
}

TEST_CASE("A part's own feature filaments win over its object's", "[FeatureFilamentParts]")
{
    DynamicPrintConfig config = three_filaments();
    Print print;
    Model model;
    make_object(print, model, config, 2);
    ModelObject *object = model.objects.front();
    object->config.set("extruder", 1);
    object->config.set("wall_filament", 3);
    object->config.set("sparse_infill_filament", 3);
    object->volumes[0]->config.set("extruder", 1);
    object->volumes[1]->config.set("extruder", 2);
    object->volumes[1]->config.set("sparse_infill_filament", 1);
    object->volumes[1]->config.set("outer_wall_filament", 3);
    // Default (0) on the part drops the object's choice: the part's own filament prints its walls.
    object->volumes[1]->config.set("wall_filament", 0);
    print.apply(model, config);

    const PrintRegionConfig &a = part_region(print, 0);
    const PrintRegionConfig &b = part_region(print, 1);
    CHECK(a.sparse_infill_filament.value == 3);
    CHECK(b.sparse_infill_filament.value == 1);
    CHECK(a.outer_wall_filament.value == 0);
    CHECK(b.outer_wall_filament.value == 3);
    CHECK(a.wall_filament.value == 3);
    CHECK(b.wall_filament.value == 2);
}

TEST_CASE("A part with no feature filaments anywhere keeps its own filament", "[FeatureFilamentParts][GCode]")
{
    // Unchanged behaviour: an assembly coloured per part, with process feature filaments.
    DynamicPrintConfig config = three_filaments();
    config.set_deserialize_strict({ { "wall_filament", "3" }, { "sparse_infill_filament", "3" }, { "solid_infill_filament", "3" } });
    Print print;
    Model model;
    make_object(print, model, config, 2);
    ModelObject *object = model.objects.front();
    object->config.set("extruder", 1);
    object->volumes[0]->config.set("extruder", 1);
    object->volumes[1]->config.set("extruder", 2);
    print.apply(model, config);

    const PrintRegionConfig &a = part_region(print, 0);
    const PrintRegionConfig &b = part_region(print, 1);
    CHECK(a.wall_filament.value == 1);
    CHECK(a.sparse_infill_filament.value == 1);
    CHECK(b.wall_filament.value == 2);
    CHECK(b.sparse_infill_filament.value == 2);
    CHECK(b.solid_infill_filament.value == 2);
    const auto moves = moves_of(Test::gcode(print));
    CHECK(tools_of(moves, OUTER) == std::set<int>{ 0, 1 });
    CHECK(tools_of(moves, SPARSE) == std::set<int>{ 0, 1 });
}

TEST_CASE("A single part with its own filament keeps the object's infill filaments", "[FeatureFilamentParts][GCode]")
{
    // green11.stl in a live session: the object on filament 2 with sparse / solid infill on filament 3, and
    // the part itself carrying filament 2 (the loader drops a sole part's "extruder", the GUI does not).
    DynamicPrintConfig config = three_filaments();
    Print print;
    Model model;
    make_object(print, model, config, 1);
    ModelObject *object = model.objects.front();
    object->config.set("extruder", 2);
    object->config.set("sparse_infill_filament", 3);
    object->config.set("solid_infill_filament", 3);
    object->volumes[0]->config.set("extruder", 2);
    object->volumes[0]->config.set("outer_wall_filament", 2);
    print.apply(model, config);

    const PrintRegionConfig &rc = part_region(print, 0);
    CHECK(rc.wall_filament.value == 2);
    CHECK(rc.outer_wall_filament.value == 2);
    CHECK(rc.sparse_infill_filament.value == 3);
    CHECK(rc.solid_infill_filament.value == 3);
    const auto moves = moves_of(Test::gcode(print));
    CHECK(tools_of(moves, OUTER) == std::set<int>{ 1 });
    CHECK(tools_of(moves, INNER) == std::set<int>{ 1 });
    CHECK(tools_of(moves, SPARSE) == std::set<int>{ 2 });
    CHECK(tools_of(moves, "Internal solid infill") == std::set<int>{ 2 });
}

TEST_CASE("A modifier's filament still overrides its object's feature filaments", "[FeatureFilamentParts]")
{
    DynamicPrintConfig config = three_filaments();
    Print print;
    Model model;
    make_object(print, model, config, 1);
    ModelObject *object = model.objects.front();
    object->config.set("extruder", 1);
    object->config.set("wall_filament", 2);
    object->config.set("sparse_infill_filament", 2);
    ModelVolume *mod = object->add_volume(TriangleMesh(its_make_cube(6., 6., 6.)));
    mod->set_type(ModelVolumeType::PARAMETER_MODIFIER);
    mod->set_offset(object->volumes.front()->get_offset() + Vec3d(-3., -3., -3.));
    mod->config.set("extruder", 3);
    print.apply(model, config);

    const PrintObject *po = print.objects().front();
    // The print's own copy of the modifier (Print::apply() copies the model).
    const ModelVolume *print_mod = po->model_object()->volumes.back();
    REQUIRE(print_mod->is_modifier());
    bool seen = false;
    for (const auto &lr : po->shared_regions()->layer_ranges)
        for (const auto &vr : lr.volume_regions)
            if (vr.model_volume == print_mod && vr.parent >= 0) {
                seen = true;
                CHECK(vr.region->config().wall_filament.value == 3);
                CHECK(vr.region->config().sparse_infill_filament.value == 3);
            }
    CHECK(seen);
    CHECK(part_region(print, 0).wall_filament.value == 2);
}

TEST_CASE("Changing an object's feature filament invalidates a multi-part object", "[FeatureFilamentParts][Invalidate]")
{
    DynamicPrintConfig config = three_filaments();
    Print print;
    Model model;
    make_object(print, model, config, 2);
    ModelObject *object = model.objects.front();
    object->config.set("extruder", 1);
    object->config.set("sparse_infill_filament", 2);
    object->volumes[0]->config.set("extruder", 1);
    object->volumes[1]->config.set("extruder", 1);
    print.apply(model, config);
    const auto before = moves_of(Test::gcode(print));
    CHECK(tools_of(before, SPARSE) == std::set<int>{ 1 });
    const PrintObject *po = print.objects().front();
    REQUIRE(po->is_step_done(posInfill));
    REQUIRE(print.is_step_done(psGCodeExport));

    SECTION("sparse infill") {
        object->config.set("sparse_infill_filament", 3);
        const Print::ApplyStatus status = print.apply(model, config);
        CHECK(status != Print::APPLY_STATUS_UNCHANGED);
        CHECK(! print.is_step_done(psGCodeExport));
        CHECK(part_region(print, 0).sparse_infill_filament.value == 3);
        CHECK(part_region(print, 1).sparse_infill_filament.value == 3);
        const auto after = moves_of(Test::gcode(print));
        CHECK(tools_of(after, SPARSE) == std::set<int>{ 2 });
    }
    SECTION("walls") {
        object->config.set("wall_filament", 3);
        const Print::ApplyStatus status = print.apply(model, config);
        CHECK(status != Print::APPLY_STATUS_UNCHANGED);
        CHECK(! print.objects().front()->is_step_done(posPerimeters));
        const auto after = moves_of(Test::gcode(print));
        CHECK(tools_of(after, INNER) == std::set<int>{ 2 });
        CHECK(tools_of(after, OUTER) == std::set<int>{ 2 });
    }
    SECTION("on a part") {
        object->volumes[1]->config.set("solid_infill_filament", 3);
        const Print::ApplyStatus status = print.apply(model, config);
        CHECK(status != Print::APPLY_STATUS_UNCHANGED);
        CHECK(! print.is_step_done(psGCodeExport));
        CHECK(part_region(print, 1).solid_infill_filament.value == 3);
        CHECK(part_region(print, 0).solid_infill_filament.value == 1);
    }
}

// Owner hand test of #1443: green11.stl (one part) had outer_wall_filament on its part in the project. The
// object list shows a single part as its object, so the user's Outer wall edit went to the object, the hidden
// part value kept winning, and nothing changed or resliced. Loading now moves a sole part's feature filaments
// to the object (hoist_sole_part_feature_filaments), keeping what prints.
TEST_CASE("A single part's feature filaments move to its object on load", "[FeatureFilamentParts][Invalidate]")
{
    DynamicPrintConfig config = three_filaments();
    Print print;
    Model model;
    make_object(print, model, config, 1);
    ModelObject *object = model.objects.front();
    object->config.set("extruder", 2);
    object->config.set("sparse_infill_filament", 3);
    object->config.set("solid_infill_filament", 3);
    object->volumes[0]->config.set("outer_wall_filament", 2);
    object->volumes[0]->config.set("wall_filament", 0);
    print.apply(model, config);
    const PrintRegionConfig before = part_region(print, 0);
    CHECK(before.outer_wall_filament.value == 2);
    CHECK(before.wall_filament.value == 2);
    CHECK(before.sparse_infill_filament.value == 3);

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string file = (tmp_root / "sole_part_feature_filaments.3mf").string();
    // The loader counts physical filaments by their colours; ids above them (mixed / image rows) stay on the part.
    config.option<ConfigOptionStrings>("filament_colour", true)->values = { "#FF0000", "#00FF00", "#0000FF" };
    StoreParams store_params;
    store_params.path     = file.c_str();
    store_params.model    = &model;
    store_params.config   = &config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(store_params));

    Model                     loaded;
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
    REQUIRE(loaded_ok);
    REQUIRE(loaded.objects.size() == 1);
    ModelObject *lo = loaded.objects.front();
    REQUIRE(lo->volumes.size() == 1);
    CHECK(! lo->volumes.front()->config.has("outer_wall_filament"));
    CHECK(! lo->volumes.front()->config.has("wall_filament"));
    REQUIRE(lo->config.has("outer_wall_filament"));
    CHECK(lo->config.opt_int("outer_wall_filament") == 2);

    // The same region config as before the round trip: G-code unchanged.
    Print reloaded;
    reloaded.apply(loaded, config);
    const PrintRegionConfig after = part_region(reloaded, 0);
    CHECK(after.outer_wall_filament.value == before.outer_wall_filament.value);
    CHECK(after.wall_filament.value == before.wall_filament.value);
    CHECK(after.sparse_infill_filament.value == before.sparse_infill_filament.value);
    CHECK(after.solid_infill_filament.value == before.solid_infill_filament.value);
    CHECK(tools_of(moves_of(Test::gcode(reloaded)), OUTER) == std::set<int>{ 1 });
    REQUIRE(reloaded.objects().front()->is_step_done(posPerimeters));

    // The Outer wall the user edits on the object now prints, and reslices.
    lo->config.set("outer_wall_filament", 3);
    const Print::ApplyStatus status = reloaded.apply(loaded, config);
    CHECK(status != Print::APPLY_STATUS_UNCHANGED);
    CHECK(! reloaded.objects().front()->is_step_done(posPerimeters));
    CHECK(part_region(reloaded, 0).outer_wall_filament.value == 3);
    CHECK(tools_of(moves_of(Test::gcode(reloaded)), OUTER) == std::set<int>{ 2 });
}

TEST_CASE("Hoisting a single part's feature filaments keeps what prints", "[FeatureFilamentParts]")
{
    DynamicPrintConfig config = three_filaments();
    Print print;
    Model model;
    make_object(print, model, config, 1);
    ModelObject *object = model.objects.front();
    ModelVolume *part   = object->volumes.front();
    object->config.set("extruder", 2);
    object->config.set("wall_filament", 3);
    object->config.set("sparse_infill_filament", 3);
    part->config.set("sparse_infill_filament", 0);
    part->config.set("outer_wall_filament", 1);

    SECTION("without a part filament a part Default is ignored") {
        print.apply(model, config);
        const PrintRegionConfig before = part_region(print, 0);
        CHECK(hoist_sole_part_feature_filaments(*object));
        CHECK(part->config.empty());
        CHECK(object->config.opt_int("sparse_infill_filament") == 3);
        CHECK(object->config.opt_int("outer_wall_filament") == 1);
        print.apply(model, config);
        CHECK(part_region(print, 0).sparse_infill_filament.value == before.sparse_infill_filament.value);
        CHECK(part_region(print, 0).outer_wall_filament.value == before.outer_wall_filament.value);
        CHECK(part_region(print, 0).wall_filament.value == before.wall_filament.value);
    }
    SECTION("with a part filament a part Default drops the object's choice") {
        part->config.set("extruder", 1);
        print.apply(model, config);
        const PrintRegionConfig before = part_region(print, 0);
        CHECK(before.sparse_infill_filament.value == 1);
        CHECK(hoist_sole_part_feature_filaments(*object));
        CHECK(part->config.has("extruder"));
        CHECK(! part->config.has("sparse_infill_filament"));
        CHECK(object->config.opt_int("sparse_infill_filament") == 0);
        print.apply(model, config);
        CHECK(part_region(print, 0).sparse_infill_filament.value == before.sparse_infill_filament.value);
        CHECK(part_region(print, 0).outer_wall_filament.value == before.outer_wall_filament.value);
        CHECK(part_region(print, 0).wall_filament.value == before.wall_filament.value);
    }
    SECTION("a mixed or image row id stays on the part") {
        part->config.set("wall_filament", 4);
        CHECK(hoist_sole_part_feature_filaments(*object, 3));
        CHECK(part->config.opt_int("wall_filament") == 4);
        CHECK(object->config.opt_int("wall_filament") == 3);
        CHECK(! part->config.has("outer_wall_filament"));
    }
    SECTION("an object with several parts is left alone") {
        object->add_volume(TriangleMesh(its_make_cube(5., 5., 5.)))->set_type(ModelVolumeType::MODEL_PART);
        CHECK(! hoist_sole_part_feature_filaments(*object));
        CHECK(part->config.has("outer_wall_filament"));
    }
}
