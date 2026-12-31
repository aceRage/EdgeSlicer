// Per-nozzle process P1 (tests/design_per_nozzle_process.md, owner decisions 2026-10-29): the
// per-extruder process slot resolver, the per-nozzle process fill, the PresetBundle selection on real
// U1 / H2D profiles, and the project round trip.

#include <catch2/catch.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/NozzleOverride.hpp"
#include "libslic3r/NozzleProcess.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Print.hpp"
#include "../fff_print/test_data.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <memory>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

const std::vector<int>         H2D_IDS      = { 1, 1, 1, 2, 2, 2, 2 };
const std::vector<std::string> H2D_VARIANTS = { "Direct Drive Standard", "Direct Drive High Flow", "Direct Drive E3D High Flow",
                                                "Direct Drive Standard", "Direct Drive High Flow", "Direct Drive TPU High Flow",
                                                "Direct Drive E3D High Flow" };

// Two H2D filaments over the 7-slot process layout of the BBL dual processes.
DynamicPrintConfig h2d_like(const std::vector<int> &filament_map, const std::vector<int> &volume_types, bool flag)
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_filaments(2);
    cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values                 = { 0.4, 0.4 };
    cfg.option<ConfigOptionBool>("single_extruder_multi_material", true)->value     = false;
    cfg.option<ConfigOptionStrings>("extruder_variant_list", true)->values          = { "Direct Drive Standard,Direct Drive High Flow",
                                                                                        "Direct Drive Standard,Direct Drive High Flow" };
    cfg.option<ConfigOptionInts>("print_extruder_id", true)->values                 = H2D_IDS;
    cfg.option<ConfigOptionStrings>("print_extruder_variant", true)->values         = H2D_VARIANTS;
    cfg.option<ConfigOptionStrings>("process_flow_support", true)->values           = { FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW };
    cfg.option<ConfigOptionFloats>("outer_wall_speed", true)->values                = { 200, 500, 510, 201, 501, 502, 503 };
    cfg.option<ConfigOptionInts>("filament_map", true)->values                      = filament_map;
    cfg.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values      = volume_types;
    cfg.option<ConfigOptionBool>("process_extruder_values", true)->value            = flag;
    return cfg;
}

const int STD = int(fvtStandard);
const int HF  = int(fvtHighFlow);

} // namespace

TEST_CASE("Process slots stay the flow-mode columns until the extruder slots differ", "[NozzleProcess][Resolver]")
{
    const DynamicPrintConfig cfg = h2d_like({ 1, 2 }, { STD, STD }, false);
    CHECK(process_config_idx(cfg, 7, 0) == 0);
    CHECK(process_config_idx(cfg, 7, 1) == 0);
    CHECK(get_value_at(cfg, *cfg.option<ConfigOptionFloats>("outer_wall_speed"), ConfigFlowDomain::Process, 1) == 200.);
    const ResolvedFilamentFlow cache = ResolvedFilamentFlow::resolve(cfg);
    CHECK(cache.process_layout_size == 0);
    CHECK(cache.process_config_idx_for(cfg, 7, 1) == 0);
}

TEST_CASE("A filament reads its own extruder's slot when the process carries per-extruder values", "[NozzleProcess][Resolver]")
{
    SECTION("left Standard, right Standard")
    {
        const DynamicPrintConfig cfg = h2d_like({ 1, 2 }, { STD, STD }, true);
        CHECK(process_config_idx(cfg, 7, 0) == 0);
        CHECK(process_config_idx(cfg, 7, 1) == 3);
        CHECK(get_value_at(cfg, *cfg.option<ConfigOptionFloats>("outer_wall_speed"), ConfigFlowDomain::Process, 1) == 201.);
        // A flow-mode vector (a user preset that saved two values, a per-object override) keeps its column.
        CHECK(process_config_idx(cfg, 2, 1) == 0);
        const ResolvedFilamentFlow cache = ResolvedFilamentFlow::resolve(cfg);
        CHECK(cache.process_layout_size == 7);
        CHECK(cache.process_config_idx_for(cfg, 7, 0) == 0);
        CHECK(cache.process_config_idx_for(cfg, 7, 1) == 3);
        CHECK(cache.process_config_idx_for(cfg, 2, 1) == 0);
    }
    SECTION("High Flow filaments")
    {
        const DynamicPrintConfig cfg = h2d_like({ 1, 2 }, { HF, HF }, true);
        CHECK(process_config_idx(cfg, 7, 0) == 1);
        CHECK(process_config_idx(cfg, 7, 1) == 4);
    }
    SECTION("filament_map swaps the sides")
    {
        const DynamicPrintConfig cfg = h2d_like({ 2, 1 }, { STD, HF }, true);
        CHECK(process_config_idx(cfg, 7, 0) == 3);
        CHECK(process_config_idx(cfg, 7, 1) == 1);
    }
    SECTION("both filaments on the right nozzle")
    {
        const DynamicPrintConfig cfg = h2d_like({ 2, 2 }, { STD, STD }, true);
        CHECK(process_config_idx(cfg, 7, 0) == 3);
        CHECK(process_config_idx(cfg, 7, 1) == 3);
    }
}

TEST_CASE("The resolver follows the H2C / H2D Pro and X2D slot layouts", "[NozzleProcess][Resolver]")
{
    SECTION("five slots, extruder 2 with TPU High Flow")
    {
        DynamicPrintConfig cfg = h2d_like({ 1, 2 }, { STD, HF }, true);
        cfg.option<ConfigOptionInts>("print_extruder_id")->values = { 1, 1, 2, 2, 2 };
        cfg.option<ConfigOptionStrings>("print_extruder_variant")->values = { "Direct Drive Standard", "Direct Drive High Flow",
                                                                              "Direct Drive Standard", "Direct Drive High Flow",
                                                                              "Direct Drive TPU High Flow" };
        CHECK(process_config_idx(cfg, 5, 0) == 0);
        CHECK(process_config_idx(cfg, 5, 1) == 3);
    }
    SECTION("four slots")
    {
        DynamicPrintConfig cfg = h2d_like({ 1, 2 }, { HF, STD }, true);
        cfg.option<ConfigOptionInts>("print_extruder_id")->values = { 1, 1, 2, 2 };
        cfg.option<ConfigOptionStrings>("print_extruder_variant")->values = { "Direct Drive Standard", "Direct Drive High Flow",
                                                                              "Direct Drive Standard", "Direct Drive High Flow" };
        CHECK(process_config_idx(cfg, 4, 0) == 1);
        CHECK(process_config_idx(cfg, 4, 1) == 2);
    }
    SECTION("the X2D's Bowden second extruder")
    {
        DynamicPrintConfig cfg = h2d_like({ 1, 2 }, { STD, HF }, true);
        cfg.option<ConfigOptionInts>("print_extruder_id")->values = { 1, 1, 1, 2, 2, 2 };
        cfg.option<ConfigOptionStrings>("print_extruder_variant")->values = { "Direct Drive Standard", "Direct Drive High Flow",
                                                                              "Direct Drive E3D High Flow", "Bowden Standard",
                                                                              "Bowden High Flow", "Bowden E3D High Flow" };
        CHECK(process_config_idx(cfg, 6, 1) == 4);
    }
    SECTION("a single extruder with three variants (H2S) is no per-extruder layout")
    {
        DynamicPrintConfig cfg = h2d_like({ 1, 1 }, { STD, STD }, true);
        cfg.option<ConfigOptionInts>("print_extruder_id")->values = { 1, 1, 1 };
        cfg.option<ConfigOptionStrings>("print_extruder_variant")->values = { "Direct Drive Standard", "Direct Drive High Flow",
                                                                              "Direct Drive E3D High Flow" };
        CHECK(process_extruder_variant_slots(cfg).empty());
        CHECK(process_config_idx(cfg, 3, 1) == 0);
    }
}

TEST_CASE("A toolchanger's filament prints on its own tool whatever filament_map says", "[NozzleProcess][Resolver]")
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_filaments(4);
    cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values = { 0.4, 0.4, 0.6, 0.6 };
    cfg.option<ConfigOptionInts>("filament_map", true)->values      = { 1, 1, 1, 1 };
    for (unsigned int f = 0; f < 4; ++f)
        CHECK(process_extruder_for_filament(cfg, f, 4) == f);
}

TEST_CASE("Only Standard / High Flow slots that differ from extruder 1 mark per-extruder values", "[NozzleProcess][Resolver]")
{
    DynamicPrintConfig cfg = h2d_like({ 1, 2 }, { STD, STD }, false);
    cfg.option<ConfigOptionFloats>("outer_wall_speed")->values = { 200, 500, 510, 200, 500, 777, 888 };
    CHECK_FALSE(process_extruder_slots_differ(cfg)); // only the TPU / E3D slots differ: never read
    cfg.option<ConfigOptionFloats>("outer_wall_speed")->values = { 200, 500, 510, 150, 500, 500, 500 };
    CHECK(process_extruder_slots_differ(cfg));
    // A flow-mode vector says nothing about extruders.
    cfg.option<ConfigOptionFloats>("outer_wall_speed")->values = { 200, 500 };
    CHECK_FALSE(process_extruder_slots_differ(cfg));
    // slow_down_layers is read once for the print: not a per-nozzle key.
    cfg.option<ConfigOptionInts>("slow_down_layers", true)->values = { 1, 1, 1, 5, 5, 5, 5 };
    CHECK_FALSE(process_extruder_slots_differ(cfg));
    CHECK_FALSE(is_per_nozzle_process_option("slow_down_layers"));
    CHECK(is_per_nozzle_process_option("outer_wall_speed"));
    CHECK(per_nozzle_process_options().size() + 4 == process_flow_variant_options().size());
}

TEST_CASE("Variant names map to flow modes, with TPU / E3D High Flow per D6", "[NozzleProcess][Resolver]")
{
    CHECK(process_variant_flow_mode("Direct Drive Standard") == STD);
    CHECK(process_variant_flow_mode("Bowden High Flow") == HF);
    CHECK(process_variant_flow_mode("Direct Drive E3D High Flow") == -1);
    CHECK(process_variant_fill_mode("Direct Drive TPU High Flow") == fvtStandard);
    CHECK(process_variant_fill_mode("Direct Drive E3D High Flow") == fvtHighFlow);
    CHECK(process_variant_fill_mode("Direct Drive TPU285") == fvtStandard);
}

namespace {

// A U1 0.4+0.6: four tools, a Standard / High Flow process with no extruder layout.
DynamicPrintConfig u1_mixed()
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_filaments(4);
    cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values             = { 0.4, 0.4, 0.6, 0.6 };
    cfg.option<ConfigOptionBool>("single_extruder_multi_material", true)->value = false;
    cfg.option<ConfigOptionStrings>("process_flow_support", true)->values       = { FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW };
    cfg.option<ConfigOptionFloats>("outer_wall_speed", true)->values            = { 200, 300 };
    cfg.option<ConfigOptionFloats>("travel_speed", true)->values                = { 500, 500 };
    cfg.option<ConfigOptionInts>("slow_down_layers", true)->values              = { 3, 3 };
    return cfg;
}

DynamicPrintConfig u1_06_process()
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("process_flow_support", new ConfigOptionStrings({ FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW }));
    cfg.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 120, 180 }));
    cfg.set_key_value("travel_speed", new ConfigOptionFloats({ 400, 450 }));
    cfg.set_key_value("slow_down_layers", new ConfigOptionInts({ 9, 9 }));
    return cfg;
}

} // namespace

TEST_CASE("A U1 0.4+0.6 takes the 0.6 process's speeds on its 0.6 tools", "[NozzleProcess][Fill]")
{
    DynamicPrintConfig       cfg = u1_mixed();
    const DynamicPrintConfig p06 = u1_06_process();
    const std::vector<const DynamicPrintConfig *> sources = { nullptr, nullptr, &p06, &p06 };
    REQUIRE(fill_nozzle_process_slots(cfg, sources));

    CHECK(cfg.option<ConfigOptionInts>("print_extruder_id")->values == std::vector<int>{ 1, 1, 2, 2, 3, 3, 4, 4 });
    CHECK(cfg.option<ConfigOptionStrings>("print_extruder_variant")->values.front() == "Direct Drive Standard");
    CHECK(cfg.option<ConfigOptionStrings>("print_extruder_variant")->values[1] == "Direct Drive High Flow");
    CHECK(cfg.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 200, 300, 200, 300, 120, 180, 120, 180 });
    CHECK(cfg.option<ConfigOptionFloats>("travel_speed")->values == std::vector<double>{ 500, 500, 500, 500, 400, 450, 400, 450 });
    // Read once for the whole print: stays the plate's.
    CHECK(cfg.option<ConfigOptionInts>("slow_down_layers")->values == std::vector<int>{ 3, 3 });
    CHECK(nozzle_process_value(cfg, "outer_wall_speed", 2, false) == "120");
    CHECK(nozzle_process_value(cfg, "outer_wall_speed", 1, true) == "300");
    CHECK(process_extruder_slots_differ(cfg));
    CHECK(cfg.opt_bool("process_extruder_values"));

    // What a filament on T3 reads once Print::apply sets the flag.
    cfg.option<ConfigOptionBool>("process_extruder_values", true)->value = true;
    cfg.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values = { STD, STD, HF, STD };
    const auto &outer = *cfg.option<ConfigOptionFloats>("outer_wall_speed");
    CHECK(get_value_at(cfg, outer, ConfigFlowDomain::Process, 0) == 200.);
    CHECK(get_value_at(cfg, outer, ConfigFlowDomain::Process, 2) == 180.);
    CHECK(get_value_at(cfg, outer, ConfigFlowDomain::Process, 3) == 120.);

    SECTION("filling again changes nothing")
    {
        DynamicPrintConfig again = cfg;
        REQUIRE(fill_nozzle_process_slots(again, sources));
        CHECK(again.diff(cfg).empty());
    }
}

TEST_CASE("A per-nozzle process fills only that nozzle's slots of an H2D process", "[NozzleProcess][Fill]")
{
    DynamicPrintConfig cfg = h2d_like({ 1, 2 }, { STD, STD }, false);
    DynamicPrintConfig right;
    right.set_key_value("print_extruder_id", new ConfigOptionInts(H2D_IDS));
    right.set_key_value("print_extruder_variant", new ConfigOptionStrings(H2D_VARIANTS));
    right.set_key_value("process_flow_support", new ConfigOptionStrings({ FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW }));
    right.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 90, 91, 92, 150, 151, 152, 153 }));
    REQUIRE(fill_nozzle_process_slots(cfg, { nullptr, &right }));
    // Left untouched; right Standard / High Flow from the right process's own right slots; TPU High Flow
    // from its Standard slot, E3D High Flow from its High Flow slot (D6).
    CHECK(cfg.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 200, 500, 510, 150, 151, 150, 151 });
    CHECK(cfg.option<ConfigOptionInts>("print_extruder_id")->values == H2D_IDS);

    SECTION("a process with only flow-mode columns")
    {
        DynamicPrintConfig plate = h2d_like({ 1, 2 }, { STD, STD }, false);
        DynamicPrintConfig flat;
        flat.set_key_value("process_flow_support", new ConfigOptionStrings({ FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW }));
        flat.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 60, 70 }));
        REQUIRE(fill_nozzle_process_slots(plate, { nullptr, &flat }));
        CHECK(plate.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 200, 500, 510, 60, 70, 60, 70 });
    }
    SECTION("a plate vector a user preset cut to two values is spread over the layout first")
    {
        DynamicPrintConfig plate = h2d_like({ 1, 2 }, { STD, STD }, false);
        plate.option<ConfigOptionFloats>("outer_wall_speed")->values = { 33, 44 };
        DynamicPrintConfig flat;
        flat.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 60 }));
        REQUIRE(fill_nozzle_process_slots(plate, { nullptr, &flat }));
        CHECK(plate.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 33, 44, 44, 60, 60, 60, 60 });
    }
}

TEST_CASE("A nozzle without its own process keeps printing what it printed before", "[NozzleProcess][Fill]")
{
    // The X2D's system processes hold different Bowden slots that nothing ever read; an older user preset
    // edited only the first column. Neither may start printing differently because the other nozzle got a
    // process of its own.
    DynamicPrintConfig cfg = h2d_like({ 1, 2 }, { STD, STD }, false);
    cfg.option<ConfigOptionInts>("print_extruder_id")->values = { 1, 1, 1, 2, 2, 2 };
    cfg.option<ConfigOptionStrings>("print_extruder_variant")->values = { "Direct Drive Standard", "Direct Drive High Flow",
                                                                          "Direct Drive E3D High Flow", "Bowden Standard",
                                                                          "Bowden High Flow", "Bowden E3D High Flow" };
    cfg.option<ConfigOptionFloats>("outer_wall_speed")->values = { 60, 61, 62, 50, 51, 52 };
    DynamicPrintConfig left;
    left.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 40 }));
    REQUIRE(fill_nozzle_process_slots(cfg, { &left, nullptr }));
    CHECK(cfg.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 40, 40, 40, 60, 61, 61 });
    CHECK(cfg.opt_bool("process_extruder_values"));

    SECTION("unless the process was split per nozzle")
    {
        DynamicPrintConfig split = h2d_like({ 1, 2 }, { STD, STD }, true);
        split.option<ConfigOptionFloats>("outer_wall_speed")->values = { 200, 500, 510, 150, 450, 502, 503 };
        DynamicPrintConfig left7;
        left7.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 40 }));
        REQUIRE(fill_nozzle_process_slots(split, { &left7, nullptr }));
        CHECK(split.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 40, 40, 40, 150, 450, 502, 503 });
    }
}

TEST_CASE("No per-nozzle process, or one nozzle, leaves the config alone", "[NozzleProcess][Fill]")
{
    DynamicPrintConfig       cfg    = u1_mixed();
    const DynamicPrintConfig before = cfg;
    CHECK_FALSE(fill_nozzle_process_slots(cfg, {}));
    CHECK_FALSE(fill_nozzle_process_slots(cfg, { nullptr, nullptr, nullptr, nullptr }));
    CHECK(cfg.diff(before).empty());

    DynamicPrintConfig single = DynamicPrintConfig::full_print_config();
    const DynamicPrintConfig p06 = u1_06_process();
    CHECK_FALSE(fill_nozzle_process_slots(single, { &p06 }));

    CHECK_FALSE(has_nozzle_process_presets(cfg));
    cfg.option<ConfigOptionStrings>("nozzle_process_presets", true)->values = { "", "" };
    CHECK_FALSE(has_nozzle_process_presets(cfg));
    cfg.option<ConfigOptionStrings>("nozzle_process_presets", true)->values = { "", "", "P" };
    CHECK(nozzle_process_preset_names(cfg) == std::vector<std::string>{ "P" });
}

// ---- Projects -----------------------------------------------------------------------------------

namespace {

boost::filesystem::path nozzle_process_tmp_dir()
{
    const boost::filesystem::path dir = boost::filesystem::temp_directory_path() / ("snorca_tests_nozzle_process_" + std::to_string(get_current_pid()));
    boost::filesystem::create_directories(dir);
    Slic3r::set_temporary_dir(dir.string());
    return dir;
}

bool round_trip_project(DynamicPrintConfig store_config, DynamicPrintConfig &dst_config)
{
    Model        src_model;
    ModelObject *object = src_model.add_object();
    object->name        = "cube";
    object->add_volume(make_cube(10., 10., 10.))->name = "cube";
    object->add_instance();
    object->ensure_on_bed();

    const std::string file = (nozzle_process_tmp_dir() / "nozzle_process_project.3mf").string();
    StoreParams       store_params;
    store_params.path     = file.c_str();
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    if (!store_bbs_3mf(store_params))
        return false;

    Model                     dst_model;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool loaded = load_bbs_3mf(file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets, &is_bbl_3mf,
                                     &file_version, nullptr,
                                     LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances |
                                         LoadStrategy::Silence);
    release_PlateData_list(plate_data);
    boost::filesystem::remove(file);
    return loaded;
}

} // namespace

TEST_CASE("A project with per-nozzle processes saves and reopens with its selection and values", "[NozzleProcess][3mf]")
{
    DynamicPrintConfig cfg = u1_mixed();
    const DynamicPrintConfig p06 = u1_06_process();
    cfg.option<ConfigOptionStrings>("nozzle_process_presets", true)->values = { "", "", "0.30mm Standard @Snapmaker U1 (0.6 nozzle)",
                                                                                 "0.30mm Standard @Snapmaker U1 (0.6 nozzle)" };
    REQUIRE(fill_nozzle_process_slots(cfg, { nullptr, nullptr, &p06, &p06 }));

    DynamicPrintConfig loaded;
    REQUIRE(round_trip_project(cfg, loaded));
    for (const char *key : { "nozzle_process_presets", "print_extruder_id", "print_extruder_variant", "outer_wall_speed", "travel_speed" }) {
        INFO("option " << key);
        REQUIRE(loaded.has(key));
        CHECK(*loaded.option(key) == *cfg.option(key));
    }
    // The CLI fills a loaded project again by name; with the same process that changes nothing.
    DynamicPrintConfig again = loaded;
    REQUIRE(fill_nozzle_process_slots(again, { nullptr, nullptr, &p06, &p06 }));
    CHECK(*again.option("outer_wall_speed") == *loaded.option("outer_wall_speed"));
}

TEST_CASE("A project saved before per-nozzle processes reopens unchanged", "[NozzleProcess][3mf]")
{
    DynamicPrintConfig cfg = u1_mixed();
    cfg.erase("nozzle_process_presets");
    cfg.erase("process_extruder_values");
    DynamicPrintConfig loaded;
    REQUIRE(round_trip_project(cfg, loaded));
    CHECK_FALSE(has_nozzle_process_presets(loaded));
    CHECK(*loaded.option("outer_wall_speed") == *cfg.option("outer_wall_speed"));
    // Nothing chosen: the fill leaves it alone, so it slices as before.
    DynamicPrintConfig filled = loaded;
    CHECK_FALSE(fill_nozzle_process_slots(filled, { nullptr, nullptr, nullptr, nullptr }));
    CHECK(filled.diff(loaded).empty());
}

TEST_CASE("A config with a key this build does not know loads without it", "[NozzleProcess][3mf]")
{
    // What an older EdgeSlicer meets in a newer project: unknown keys are dropped, the rest loads.
    const std::string file = (nozzle_process_tmp_dir() / "future_keys.json").string();
    {
        boost::nowide::ofstream os(file);
        os << "{\n  \"name\": \"future\",\n  \"from\": \"project\",\n  \"version\": \"9.9.9.9\",\n"
              "  \"nozzle_process_presets_from_the_future\": [\"\", \"x\"],\n"
              "  \"outer_wall_speed\": [\"77\", \"88\"]\n}\n";
    }
    DynamicPrintConfig                 cfg;
    ConfigSubstitutionContext          ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    std::map<std::string, std::string> key_values;
    std::string                        reason;
    CHECK(cfg.load_from_json(file, ctxt, false, key_values, reason) == 0);
    CHECK_FALSE(cfg.has("nozzle_process_presets_from_the_future"));
    CHECK(cfg.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 77, 88 });
    boost::filesystem::remove(file);
}

// ---- PresetBundle on the shipped profiles -------------------------------------------------------

namespace {

PresetBundle &vendor_bundle(const std::string &vendor)
{
    static std::map<std::string, std::unique_ptr<PresetBundle>> bundles;
    static std::unique_ptr<PresetBundle>                        library;
    auto it = bundles.find(vendor);
    if (it != bundles.end())
        return *it->second;
    const std::string saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("nozzle_process_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    if (!library) {
        library = std::make_unique<PresetBundle>();
        library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
    }
    auto bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *(bundles[vendor] = std::move(bundle));
}

bool contains(const std::vector<std::string> &names, const std::string &name)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

} // namespace

TEST_CASE("A U1 0.4+0.6 offers 0.6 processes for its 0.6 tools and fills them at full_config", "[NozzleProcess][PresetBundle]")
{
    PresetBundle &b = vendor_bundle("Snapmaker");
    REQUIRE(b.printers.select_preset_by_name("Snapmaker U1 (0.4+0.6 nozzle)", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @Snapmaker U1 (0.4+0.6 nozzle)", true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    b.project_config.option<ConfigOptionStrings>("nozzle_process_presets", true)->values.clear();

    const std::string p06 = "0.30mm Standard @Snapmaker U1 (0.6 nozzle)";
    const std::string p04 = "0.20mm Standard @Snapmaker U1 (0.4 nozzle)";
    CHECK(contains(b.nozzle_process_candidates(2), p06));
    CHECK_FALSE(contains(b.nozzle_process_candidates(2), p04));
    CHECK(contains(b.nozzle_process_candidates(0), p04));
    CHECK_FALSE(contains(b.nozzle_process_candidates(0), p06));
    // The machine's own 0.4+0.6 process claims no single nozzle size: offered on every tool.
    CHECK(contains(b.nozzle_process_candidates(3), "0.20mm Standard @Snapmaker U1 (0.4+0.6 nozzle)"));

    const DynamicPrintConfig plain = b.full_config();
    CHECK(plain.option<ConfigOptionInts>("print_extruder_id")->values.size() == 1);

    REQUIRE(b.set_nozzle_process(2, p06));
    REQUIRE(b.set_nozzle_process(3, p06));
    CHECK(b.nozzle_process_selection() == std::vector<std::string>{ "", "", p06, p06 });
    const DynamicPrintConfig filled = b.full_config();
    const Preset            *p06_preset = b.prints.find_preset(p06, false);
    REQUIRE(p06_preset != nullptr);
    // One slot per tool and declared flow mode of the plate's process.
    const auto  *modes      = plain.option<ConfigOptionStrings>("process_flow_support");
    const size_t mode_count = modes != nullptr && !modes->values.empty() ? modes->values.size() : 1;
    CHECK(filled.option<ConfigOptionInts>("print_extruder_id")->values.size() == 4 * mode_count);
    for (const char *key : { "outer_wall_speed", "inner_wall_speed", "sparse_infill_speed", "travel_speed", "default_acceleration" }) {
        INFO("option " << key);
        CHECK(nozzle_process_value(filled, key, 2, false) == static_cast<const ConfigOptionVectorBase *>(p06_preset->config.option(key))->vserialize()[0]);
        CHECK(nozzle_process_value(filled, key, 0, false) == static_cast<const ConfigOptionVectorBase *>(plain.option(key))->vserialize()[0]);
    }
    // Geometry stays the plate's.
    CHECK(filled.opt_float("layer_height") == plain.opt_float("layer_height"));
    CHECK(*filled.option("outer_wall_line_width") == *plain.option("outer_wall_line_width"));

    // Back to the plate's process on every tool: the stored list empties and full_config is as before.
    REQUIRE(b.set_nozzle_process(2, ""));
    REQUIRE(b.set_nozzle_process(3, ""));
    CHECK(b.project_config.option<ConfigOptionStrings>("nozzle_process_presets")->values.empty());
    CHECK(b.full_config().diff(plain).empty());
}

TEST_CASE("No shipped dual-extruder process asks for per-extruder values", "[NozzleProcess][PresetBundle]")
{
    // Stock jobs stay byte-identical: the slicer reads extruder slots only for a process that asks.
    PresetBundle &b = vendor_bundle("BBL");
    size_t        layouts = 0;
    for (const Preset &preset : b.prints.get_presets()) {
        if (!preset.is_system || process_extruder_variant_slots(preset.config).empty())
            continue;
        ++layouts;
        INFO("process " << preset.name);
        const auto *flag = preset.config.option<ConfigOptionBool>("process_extruder_values");
        CHECK((flag == nullptr || !flag->value));
    }
    CHECK(layouts >= 30); // H2D, H2D Pro, H2C and X2D processes
}

TEST_CASE("An H2D offers processes per side and drops a choice that no longer fits", "[NozzleProcess][PresetBundle]")
{
    PresetBundle &b = vendor_bundle("BBL");
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2D 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H2D", true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    b.project_config.option<ConfigOptionStrings>("nozzle_process_presets", true)->values.clear();

    CHECK(contains(b.nozzle_process_candidates(1), "0.16mm Standard @BBL H2D"));
    CHECK_FALSE(contains(b.nozzle_process_candidates(1), "0.30mm Standard @BBL H2D 0.6 nozzle"));
    REQUIRE(b.set_nozzle_process(1, "0.16mm Standard @BBL H2D"));
    CHECK_FALSE(b.prune_nozzle_processes());

    // A right nozzle of 0.6: the H2D 0.6 processes fit it, the 0.4 choice is dropped.
    b.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter")->values = { 0.4, 0.6 };
    CHECK(contains(b.nozzle_process_candidates(1), "0.30mm Standard @BBL H2D 0.6 nozzle"));
    CHECK(b.prune_nozzle_processes());
    CHECK(b.nozzle_process_selection() == std::vector<std::string>{ "", "" });
    b.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter")->values = { 0.4, 0.4 };
}

// ---- One process edited per nozzle, end to end --------------------------------------------------

namespace {

// Two blocks on an H2D, block i printed by filament i, filament i on extruder i (Left, Right).
std::string slice_h2d_two_blocks(DynamicPrintConfig cfg)
{
    cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "1,2" }, { "enable_prime_tower", "0" },
                                 { "enable_arc_fitting", "0" }, { "slow_down_for_layer_cooling", "0,0" } });
    Model model;
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "block" + std::to_string(i + 1);
        TriangleMesh mesh   = Test::mesh(Test::TestMesh::cube_20x20x20);
        mesh.scale(Vec3f(1.f, 1.f, 0.2f));
        object->add_volume(mesh);
        object->config.set("extruder", i + 1);
        object->add_instance();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(120. + 60. * double(i), 140., 0.));
        object->ensure_on_bed();
    }
    Print print;
    print.is_BBL_printer() = true;
    print.apply(model, cfg);
    print.validate();
    print.set_status_silent();
    return Test::gcode(print);
}

// Per tool (T0 / T1 lines), the F values of extruding G1 moves, the config block skipped.
std::map<int, std::multiset<int>> feeds_per_tool(const std::string &gcode)
{
    std::map<int, std::multiset<int>> out;
    std::istringstream                in(gcode);
    std::string                       line;
    int                               tool = 0, feed = 0;
    bool                              in_cfg = false;
    static const std::regex           t_re(R"(^T([0-9]+)\b)"), f_re(R"(\bF([0-9.]+))"), e_re(R"(\bE[0-9.])");
    while (std::getline(in, line)) {
        if (line.rfind("; CONFIG_BLOCK_START", 0) == 0) in_cfg = true;
        if (line.rfind("; CONFIG_BLOCK_END", 0) == 0) { in_cfg = false; continue; }
        if (in_cfg) continue;
        std::smatch m;
        if (std::regex_search(line, m, t_re) && std::stoi(m[1].str()) < 16) { tool = std::stoi(m[1].str()); continue; }
        if (line.rfind("G1", 0) != 0) continue;
        if (std::regex_search(line, m, f_re)) feed = int(std::stod(m[1].str()));
        if (std::regex_search(line, e_re)) out[tool].insert(feed);
    }
    return out;
}

void prepare_h2d(PresetBundle &b)
{
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2D 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H2D", true));
    REQUIRE(b.filaments.select_preset_by_name("Bambu PLA Basic @BBL H2D", true));
    b.filament_presets = { "Bambu PLA Basic @BBL H2D" };
    b.set_num_filaments(2, std::vector<std::string>{ "#1943E0", "#FFFFFF" });
    b.filament_presets = { "Bambu PLA Basic @BBL H2D", "Bambu PLA Basic @BBL H2D" };
    b.update_compatible(PresetSelectCompatibleType::Never);
    b.project_config.option<ConfigOptionStrings>("nozzle_process_presets", true)->values.clear();
}

} // namespace

TEST_CASE("Editing one nozzle of a split process changes only that nozzle's G-code; linking back restores it",
          "[NozzleProcess][GCode][Split]")
{
    PresetBundle &b = vendor_bundle("BBL");
    prepare_h2d(b);
    DynamicPrintConfig &process  = b.prints.get_edited_preset().config;
    const DynamicPrintConfig original = process;
    const std::string        plain    = slice_h2d_two_blocks(b.full_config());

    // "Edit nozzles separately": nothing prints differently yet.
    REQUIRE(split_process_per_nozzle(process, 2));
    CHECK(process_nozzles_split(process));
    CHECK(feeds_per_tool(slice_h2d_two_blocks(b.full_config())) == feeds_per_tool(plain));

    // Right's (extruder 2) sparse infill 150 mm/s, as the Speed page writes it: the field bound to its slot.
    const int slot = process_nozzle_slot(process, "sparse_infill_speed", 1, fvtStandard);
    REQUIRE(slot == 3);
    CHECK(process_nozzle_slot(process, "sparse_infill_speed", 0, fvtStandard) == 0);
    process.option<ConfigOptionFloats>("sparse_infill_speed")->values[size_t(slot)] = 150.;
    const std::string edited = slice_h2d_two_blocks(b.full_config());
    const auto        before = feeds_per_tool(plain);
    const auto        after  = feeds_per_tool(edited);
    REQUIRE(after.count(0) == 1);
    REQUIRE(after.count(1) == 1);
    CHECK(after.at(0) == before.at(0));       // Left: every move as before
    CHECK(after.at(1) != before.at(1));       // Right: changed
    CHECK(after.at(1).count(150 * 60) > 0);   // ... to 150 mm/s
    CHECK(after.at(0).count(150 * 60) == 0);

    SECTION("Link nozzles from Left: the process is the original one again and slices as before")
    {
        REQUIRE(link_process_nozzles(process, 0, &original));
        CHECK_FALSE(process_nozzles_split(process));
        CHECK(process.diff(original).empty());
        CHECK(feeds_per_tool(slice_h2d_two_blocks(b.full_config())) == before);
    }
    SECTION("Link nozzles from Right: every nozzle takes Right's 150 mm/s")
    {
        REQUIRE(link_process_nozzles(process, 1, &original));
        CHECK_FALSE(process_nozzles_split(process));
        CHECK(process.option<ConfigOptionFloats>("sparse_infill_speed")->values[0] == 150.);
        const auto linked = feeds_per_tool(slice_h2d_two_blocks(b.full_config()));
        CHECK(linked.at(0).count(150 * 60) > 0);
        CHECK(linked.at(1).count(150 * 60) > 0);
    }
    process = original;
}

TEST_CASE("Splitting a process cut short by a user preset spreads every key over the layout", "[NozzleProcess][Split]")
{
    DynamicPrintConfig process = h2d_like({ 1, 2 }, { STD, STD }, false);
    process.option<ConfigOptionFloats>("outer_wall_speed")->values = { 77, 88 }; // a user preset's two values
    REQUIRE(split_process_per_nozzle(process, 2));
    CHECK(process.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 77, 88, 88, 77, 88, 77, 88 });
    CHECK(process_nozzle_slot(process, "outer_wall_speed", 1, fvtHighFlow) == 4);
    CHECK(process_nozzle_slot(process, "slow_down_layers", 1, fvtStandard) == -1); // read once per print
    CHECK_FALSE(split_process_per_nozzle(process, 1)); // one nozzle: nothing to split
}

// ==== Per-nozzle process P2 =========================================================================

TEST_CASE("A toolchanger filament prints on the tool it is assigned to", "[NozzleProcess][Assignment]")
{
    const std::vector<int> none;
    // Four tools, four filaments: filament 1 assigned to T3, filament 2 to its own T2 (0), filament 4 out of range.
    const std::vector<int> assignment = { 3, 0, 0, 9 };
    CHECK(physical_extruder_for_filament(4, 4, none, 1, assignment) == 2);
    CHECK(physical_extruder_for_filament(4, 4, none, 2, assignment) == 1);
    CHECK(physical_extruder_for_filament(4, 4, none, 3, assignment) == 2);
    CHECK(physical_extruder_for_filament(4, 4, none, 4, assignment) == 3); // 9 is not a tool: its own
    CHECK(physical_extruder_for_filament(4, 4, none, 0, assignment) == 0); // "the current filament"
    // No assignment: exactly the old answers.
    for (unsigned int f = 1; f <= 4; ++f)
        CHECK(physical_extruder_for_filament(4, 4, none, f) == f - 1);
    CHECK(assigned_nozzle_for_filament(assignment, 4, 1) == 2);
    CHECK(assigned_nozzle_for_filament(assignment, 4, 2) == -1);
    CHECK(assigned_nozzle_for_filament(assignment, 4, 5) == -1);

    // The PrintConfig overload and the process slot resolver read the same key.
    DynamicPrintConfig cfg = u1_mixed();
    cfg.option<ConfigOptionInts>("filament_nozzle_assignment", true)->values = { 3 };
    PrintConfig pc;
    pc.apply(cfg, true);
    CHECK(physical_extruder_for_filament(pc, 1) == 2);
    CHECK(physical_extruder_for_filament(pc, 2) == 1);
    CHECK(nozzle_diameter_for_filament(pc, 1) == 0.6);
    CHECK(process_extruder_for_filament(cfg, 0, 4) == 2);
    CHECK(process_extruder_for_filament(cfg, 1, 4) == 1);
    CHECK(nozzle_for_filament(cfg, 1) == 2);

    CHECK(filament_nozzle_assignment_stored({ 0, 0 }).empty());
    CHECK(filament_nozzle_assignment_stored({ 0, -2, 4 }) == std::vector<int>{ 0, 0, 4 });
}

TEST_CASE("A filament on a per-nozzle-process tool takes that process's line widths", "[NozzleProcess][Widths]")
{
    DynamicPrintConfig cfg = u1_mixed();
    cfg.set_deserialize_strict({ { "outer_wall_line_width", "0.42" }, { "inner_wall_line_width", "0.45" }, { "sparse_infill_line_width", "0.45" },
                                 { "internal_solid_infill_line_width", "0.42" }, { "top_surface_line_width", "0.42" },
                                 { "support_line_width", "0.42" }, { "line_width", "0.42" } });
    DynamicPrintConfig p06 = u1_06_process();
    p06.set_key_value("outer_wall_line_width", new ConfigOptionFloatOrPercent(0.62, false));
    p06.set_key_value("inner_wall_line_width", new ConfigOptionFloatOrPercent(0.65, false));
    p06.set_key_value("sparse_infill_line_width", new ConfigOptionFloatOrPercent(0., false)); // 0: the process's line_width
    p06.set_key_value("internal_solid_infill_line_width", new ConfigOptionFloatOrPercent(105., true));
    p06.set_key_value("top_surface_line_width", new ConfigOptionFloatOrPercent(0.6, false));
    p06.set_key_value("support_line_width", new ConfigOptionFloatOrPercent(0.6, false));
    p06.set_key_value("line_width", new ConfigOptionFloatOrPercent(0.64, false));

    SECTION("no per-nozzle process: no arrays, nothing stamped")
    {
        DynamicPrintConfig plain = cfg;
        CHECK_FALSE(fill_nozzle_line_widths(plain, { nullptr, nullptr, nullptr, nullptr }));
        CHECK(plain.option<ConfigOptionFloatsOrPercents>("nozzle_outer_wall_line_width")->values.empty());
        PrintRegionConfig region;
        region.apply(plain, true);
        const double before = region.outer_wall_line_width.value;
        stamp_nozzle_line_widths(region);
        CHECK(region.outer_wall_line_width.value == before);
    }

    SECTION("T3/T4 on the 0.6 process, filament 1 assigned to T3")
    {
        cfg.option<ConfigOptionInts>("filament_nozzle_assignment", true)->values = { 3 };
        REQUIRE(fill_nozzle_process_slots(cfg, { nullptr, nullptr, &p06, &p06 }));
        const auto &outer = cfg.option<ConfigOptionFloatsOrPercents>("nozzle_outer_wall_line_width")->values;
        REQUIRE(outer.size() == 4);
        CHECK(outer[0].value == 0.62); // filament 1 -> T3
        CHECK(outer[1].value == 0.42); // filament 2 -> its own T2: the plate's
        CHECK(outer[2].value == 0.62);
        CHECK(outer[3].value == 0.62);
        CHECK(cfg.option<ConfigOptionFloatsOrPercents>("nozzle_sparse_infill_line_width")->values[0].value == 0.64);
        CHECK(cfg.option<ConfigOptionFloatsOrPercents>("nozzle_internal_solid_infill_line_width")->values[0].percent);
        // The plate's own width keys are not touched: the stamp happens per region.
        CHECK(cfg.option<ConfigOptionFloatOrPercent>("outer_wall_line_width")->value == 0.42);

        PrintRegionConfig region;
        region.apply(cfg, true);
        region.wall_filament.value          = 1;
        region.sparse_infill_filament.value = 2;
        region.solid_infill_filament.value  = 4;
        // The top surface follows the outer wall by default (EdgeSlicer surface filaments): put it on 4 too.
        region.top_surface_filament.value   = 4;
        stamp_nozzle_line_widths(region);
        CHECK(region.outer_wall_line_width.value == 0.62);
        CHECK(region.inner_wall_line_width.value == 0.65);
        CHECK(region.sparse_infill_line_width.value == 0.45); // filament 2: the plate's
        CHECK(region.internal_solid_infill_line_width.value == 105.);
        CHECK(region.internal_solid_infill_line_width.percent);
        CHECK(region.top_surface_line_width.value == 0.6);

        // A modifier moving the walls to filament 2 stamps the plate's width back.
        region.wall_filament.value = 2;
        stamp_nozzle_line_widths(region);
        CHECK(region.outer_wall_line_width.value == 0.42);

        PrintObjectConfig object;
        object.apply(cfg, true);
        object.support_filament.value = 3;
        stamp_nozzle_line_widths(object);
        CHECK(object.support_line_width.value == 0.6);
        object.support_filament.value   = 0; // "current filament": no nozzle of its own
        object.support_line_width.value = 0.42;
        stamp_nozzle_line_widths(object);
        CHECK(object.support_line_width.value == 0.42);
    }
}

TEST_CASE("Edit nozzles separately is enabled whenever the shown nozzle uses the global setting", "[NozzleProcess][Split]")
{
    // Owner bug 2026-10-30: the button was greyed out with "Use Global Setting" on an H2D.
    CHECK(nozzle_split_control(2, false, false) == NozzleSplitControl::Split);
    CHECK(nozzle_split_control(4, false, false) == NozzleSplitControl::Split);
    CHECK(nozzle_split_control(2, true, false) == NozzleSplitControl::OwnProcess);
    CHECK(nozzle_split_control(2, true, true) == NozzleSplitControl::Link);
    CHECK(nozzle_split_control(2, false, true) == NozzleSplitControl::Link);
    CHECK(nozzle_split_control(1, false, false) == NozzleSplitControl::Hidden);
    CHECK(nozzle_split_control(0, false, false) == NozzleSplitControl::Hidden);

    // Any process on a two-nozzle printer can be split, whatever slot layout it carries.
    DynamicPrintConfig good = h2d_like({ 1, 2 }, { STD, STD }, false);
    CHECK(process_nozzles_splittable(good, 2));
    DynamicPrintConfig broken = good; // a user preset that saved its own two-entry variant list
    broken.option<ConfigOptionStrings>("print_extruder_variant")->values = { "Direct Drive Standard", "Direct Drive High Flow" };
    CHECK(process_nozzles_splittable(broken, 2));
    CHECK_FALSE(process_nozzles_splittable(good, 1));
}

TEST_CASE("A process without a per-extruder layout splits, edits per nozzle and links back unchanged", "[NozzleProcess][Split]")
{
    // The U1's processes (and user presets with a broken layout) have no print_extruder_id covering the tools.
    DynamicPrintConfig original = u1_mixed();
    original.option<ConfigOptionInts>("print_extruder_id", true)->values         = { 1 };
    original.option<ConfigOptionStrings>("print_extruder_variant", true)->values = { "Direct Drive Standard" };
    DynamicPrintConfig process = original;

    REQUIRE(split_process_per_nozzle(process, 4));
    CHECK(process_nozzles_split(process));
    CHECK(process.option<ConfigOptionInts>("print_extruder_id")->values == std::vector<int>{ 1, 1, 2, 2, 3, 3, 4, 4 });
    CHECK(process.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 200, 300, 200, 300, 200, 300, 200, 300 });
    // The first two slots are still the flow-mode columns get_config_idx() reads.
    CHECK(process.option<ConfigOptionStrings>("print_extruder_variant")->values[1] == "Direct Drive High Flow");

    const int slot = process_nozzle_slot(process, "outer_wall_speed", 2, fvtStandard);
    REQUIRE(slot == 4);
    process.option<ConfigOptionFloats>("outer_wall_speed")->values[size_t(slot)] = 99.;
    CHECK(process_extruder_slots_differ(process));
    // A filament on T3 reads it once the slicer reads the slots.
    CHECK(get_value_at(process, *process.option<ConfigOptionFloats>("outer_wall_speed"), ConfigFlowDomain::Process, 2) == 99.);
    CHECK(get_value_at(process, *process.option<ConfigOptionFloats>("outer_wall_speed"), ConfigFlowDomain::Process, 0) == 200.);

    SECTION("link from T1: the saved process again")
    {
        REQUIRE(link_process_nozzles(process, 0, &original));
        CHECK(process.diff(original).empty());
    }
    SECTION("link from T3: every tool takes 99, in the saved shape")
    {
        REQUIRE(link_process_nozzles(process, 2, &original));
        CHECK_FALSE(process_nozzles_split(process));
        CHECK(process.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 99, 300 });
        CHECK(process.option<ConfigOptionInts>("print_extruder_id")->values == std::vector<int>{ 1 });
    }
}

TEST_CASE("Layer height is held to the smallest nozzle that prints", "[NozzleProcess][LayerHeight]")
{
    DynamicPrintConfig printer;
    printer.set_key_value("nozzle_diameter", new ConfigOptionFloats({ 0.4, 0.4, 0.6, 0.6 }));
    printer.set_key_value("min_layer_height", new ConfigOptionFloats({ 0.08, 0.08, 0.12, 0.12 }));
    printer.set_key_value("max_layer_height", new ConfigOptionFloats({ 0.28, 0.28, 0.42, 0.42 }));
    double lo = 0., hi = 0.;
    // Nothing known in use: the old rule, the loosest limits.
    layer_height_limits_for_nozzles(printer, {}, lo, hi);
    CHECK(lo == 0.08);
    CHECK(hi == 0.42);
    // Only the 0.6 tools print: their limits.
    layer_height_limits_for_nozzles(printer, { 2, 3 }, lo, hi);
    CHECK(lo == 0.12);
    CHECK(hi == 0.42);
    // A 0.4 tool prints too: the 0.4's limits bind.
    layer_height_limits_for_nozzles(printer, { 2, 0 }, lo, hi);
    CHECK(lo == 0.08);
    CHECK(hi == 0.28);
    // Uniform nozzles: unchanged rule.
    printer.set_key_value("nozzle_diameter", new ConfigOptionFloats({ 0.4, 0.4, 0.4, 0.4 }));
    layer_height_limits_for_nozzles(printer, { 2 }, lo, hi);
    CHECK(lo == 0.08);
    CHECK(hi == 0.42);
}

TEST_CASE("The filament nozzle assignment saves and reopens with the project", "[NozzleProcess][Assignment][3mf]")
{
    DynamicPrintConfig cfg = u1_mixed();
    cfg.option<ConfigOptionInts>("filament_nozzle_assignment", true)->values = { 0, 0, 4 };
    DynamicPrintConfig loaded;
    REQUIRE(round_trip_project(cfg, loaded));
    REQUIRE(loaded.has("filament_nozzle_assignment"));
    CHECK(loaded.option<ConfigOptionInts>("filament_nozzle_assignment")->values == std::vector<int>{ 0, 0, 4 });
}

TEST_CASE("A U1 0.4+0.6 puts a filament on a 0.6 tool from the bundle", "[NozzleProcess][Assignment][PresetBundle]")
{
    PresetBundle &b = vendor_bundle("Snapmaker");
    REQUIRE(b.printers.select_preset_by_name("Snapmaker U1 (0.4+0.6 nozzle)", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @Snapmaker U1 (0.4+0.6 nozzle)", true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    b.project_config.option<ConfigOptionStrings>("nozzle_process_presets", true)->values.clear();
    b.project_config.option<ConfigOptionInts>("filament_nozzle_assignment", true)->values.clear();
    const size_t filaments = b.filament_presets.size();
    REQUIRE(filaments >= 1);
    REQUIRE(b.filament_nozzle_assignment_supported());

    const DynamicPrintConfig plain = b.full_config();
    REQUIRE(b.set_filament_nozzle(0, 3));
    CHECK(b.filament_assigned_nozzle(0) == 3);
    CHECK(b.filament_nozzles()[0] == 2);
    CHECK(b.filament_nozzle_assignment_summary() == "1 > T3 0.6");
    const DynamicPrintConfig assigned = b.full_config();
    CHECK(assigned.option<ConfigOptionInts>("filament_nozzle_assignment")->values == std::vector<int>{ 3 });

    // With the 0.6 process on T3, filament 1's widths come from it.
    const std::string p06 = "0.30mm Standard @Snapmaker U1 (0.6 nozzle)";
    REQUIRE(b.set_nozzle_process(2, p06));
    const DynamicPrintConfig filled     = b.full_config();
    const Preset            *p06_preset = b.prints.find_preset(p06, false);
    REQUIRE(p06_preset != nullptr);
    const auto *outer = filled.option<ConfigOptionFloatsOrPercents>("nozzle_outer_wall_line_width");
    REQUIRE(outer != nullptr);
    REQUIRE(outer->values.size() == filaments);
    CHECK(outer->values[0].value == p06_preset->config.option<ConfigOptionFloatOrPercent>("outer_wall_line_width")->value);

    // Back to its own tool: stored empty, and the job is the plain one again.
    REQUIRE(b.set_nozzle_process(2, ""));
    REQUIRE(b.set_filament_nozzle(0, 1));
    CHECK(b.project_config.option<ConfigOptionInts>("filament_nozzle_assignment")->values.empty());
    CHECK(b.full_config().diff(plain).empty());
}

TEST_CASE("Bambu grouping printers take no filament nozzle assignment", "[NozzleProcess][Assignment][PresetBundle]")
{
    PresetBundle &b = vendor_bundle("BBL");
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2D 0.4 nozzle", true));
    CHECK_FALSE(b.filament_nozzle_assignment_supported());
    CHECK_FALSE(b.set_filament_nozzle(0, 2));
    // A project carried over from a U1 keeps the key, but the H2D slices without it.
    b.project_config.option<ConfigOptionInts>("filament_nozzle_assignment", true)->values = { 2 };
    CHECK(b.full_config().option<ConfigOptionInts>("filament_nozzle_assignment")->values.empty());
    b.project_config.option<ConfigOptionInts>("filament_nozzle_assignment", true)->values.clear();
}

// ---- Owner bug 2026-11-08: a U1 with more filaments than toolheads, and a project carried between printer layouts ----------

TEST_CASE("A filament's own tool reads back as its own tool when there are more filaments than tools", "[NozzleProcess][Assignment]")
{
    // While every filament has a tool of its own, the own tool is stored as 0 (unassigned) as before.
    CHECK(filament_nozzle_assignment_value(2, 3, 4, 4) == 0);
    CHECK(filament_nozzle_assignment_value(2, 1, 4, 4) == 1);
    CHECK(filament_nozzle_assignment_value(2, 0, 4, 4) == 0);
    // Six filaments on four tools: unassigned filaments follow filament_map, so the own tool is stored as itself.
    CHECK(filament_nozzle_assignment_value(2, 3, 6, 4) == 3);
    CHECK(filament_nozzle_assignment_value(3, 4, 6, 4) == 4);
    CHECK(filament_nozzle_assignment_value(4, 2, 6, 4) == 2);

    // The stale map of the owner's project (carried over from an H2C): filaments 3-6 on extruder 2.
    const std::vector<int> fmap = { 1, 2, 2, 2, 2, 2 };
    std::vector<int>       assignment(6, 0);
    assignment[2] = filament_nozzle_assignment_value(2, 3, 6, 4);
    assignment[3] = filament_nozzle_assignment_value(3, 4, 6, 4);
    assignment    = filament_nozzle_assignment_stored(assignment);
    CHECK(physical_extruder_for_filament(4, 6, fmap, 3, assignment) == 2); // T3
    CHECK(physical_extruder_for_filament(4, 6, fmap, 4, assignment) == 3); // T4
    CHECK(physical_extruder_for_filament(4, 6, fmap, 2, assignment) == 1); // T2, untouched
}

TEST_CASE("A U1 with six filaments puts filament 3 on T3 and filament 4 on T4", "[NozzleProcess][Assignment][PresetBundle]")
{
    PresetBundle &b = vendor_bundle("Snapmaker");
    REQUIRE(b.printers.select_preset_by_name("Snapmaker U1 (0.4 nozzle)", true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    REQUIRE(b.filament_nozzle_assignment_supported());
    const std::vector<std::string> saved_filaments = b.filament_presets;
    REQUIRE(!saved_filaments.empty());
    b.filament_presets.assign(6, saved_filaments.front());
    b.project_config.option<ConfigOptionInts>("filament_nozzle_assignment", true)->values.clear();
    b.project_config.option<ConfigOptionInts>("filament_map", true)->values = { 1, 2, 2, 2, 2, 2 };

    CHECK(b.filament_nozzles()[2] == 1); // T2 before: the stale map
    CHECK(b.set_filament_nozzle(2, 3));
    CHECK(b.set_filament_nozzle(3, 4));
    const std::vector<size_t> tools = b.filament_nozzles();
    CHECK(tools[0] == 0);
    CHECK(tools[1] == 1);
    CHECK(tools[2] == 2);
    CHECK(tools[3] == 3);
    CHECK(b.project_config.option<ConfigOptionInts>("filament_nozzle_assignment")->values == std::vector<int>{ 0, 0, 3, 4 });

    b.project_config.option<ConfigOptionInts>("filament_nozzle_assignment", true)->values.clear();
    b.project_config.option<ConfigOptionInts>("filament_map", true)->values = { 1 };
    b.filament_presets = saved_filaments;
}

TEST_CASE("Printers of another filament routing layout get a fresh filament map", "[NozzleProcess][Routing]")
{
    DynamicPrintConfig u1;
    u1.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4,0.4,0.4" }, { "extruder_max_nozzle_count", "1,1,1,1" } });
    DynamicPrintConfig h2c;
    h2c.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4" }, { "extruder_max_nozzle_count", "1,6" } });
    DynamicPrintConfig h3c;
    h3c.set_deserialize_strict({ { "nozzle_diameter", "0.4" }, { "extruder_max_nozzle_count", "9" }, { "single_extruder_multi_material", "1" } });
    DynamicPrintConfig h2c_06 = h2c;
    h2c_06.set_deserialize_strict({ { "nozzle_diameter", "0.6,0.6" } });
    CHECK(filament_routing_layout(u1) != filament_routing_layout(h2c));
    CHECK(filament_routing_layout(h2c) != filament_routing_layout(h3c));
    CHECK(filament_routing_layout(u1) != filament_routing_layout(h3c));
    CHECK(filament_routing_layout(h2c) == filament_routing_layout(h2c_06)); // another nozzle size keeps the project's map
    DynamicPrintConfig h2d = h2c;
    h2d.set_deserialize_strict({ { "extruder_max_nozzle_count", "1,1" } });
    CHECK(filament_routing_layout(h2c) == filament_routing_layout(h2d)); // the same two extruders: sides and rack slots stay

    DynamicPrintConfig project;
    project.set_deserialize_strict({ { "filament_map", "1,2,2,1,1,1" },
                                     { "filament_map_mode", "Manual" },
                                     { "filament_rack_nozzle_slot", "0,2,3,0,0,0" },
                                     { "filament_side_pin", "0,2" },
                                     { "filament_rack_nozzle_diameter", "0,0.6" },
                                     { "filament_nozzle_assignment", "0,0,0,0,2" },
                                     { "extruder_ams_count", "1#1|4#0;1#0|4#2" },
                                     { "extruder_nozzle_stats", "Standard#1;Standard#4" } });
    CHECK(reset_filament_routing(project, 6));
    CHECK(project.option<ConfigOptionInts>("filament_map")->values == std::vector<int>(6, 1));
    CHECK(project.option("filament_map_mode")->getInt() == int(FilamentMapMode::fmmAutoForFlush));
    CHECK(project.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values == std::vector<int>{ 0 });
    CHECK(project.option<ConfigOptionInts>("filament_side_pin")->values == std::vector<int>{ 0 });
    CHECK(project.option<ConfigOptionFloats>("filament_rack_nozzle_diameter")->values == std::vector<double>{ 0. });
    CHECK(project.option<ConfigOptionInts>("filament_nozzle_assignment")->values.empty());
    CHECK(project.option<ConfigOptionStrings>("extruder_ams_count")->values.empty());
    CHECK(project.option<ConfigOptionStrings>("extruder_nozzle_stats")->values.empty());
    // Already fresh: nothing to do.
    CHECK_FALSE(reset_filament_routing(project, 6));
}

TEST_CASE("Switching an H3C project to an H2C resets its rack pins and map, a nozzle size change does not", "[NozzleProcess][Routing][PresetBundle]")
{
    PresetBundle &b = vendor_bundle("BBL");
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H3C 0.4 nozzle", true));
    b.note_filament_routing_layout();
    CHECK_FALSE(b.update_filament_routing_for_printer()); // same printer
    const size_t filaments = b.filament_presets.size();
    b.project_config.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values = { 0, 2 };
    b.project_config.option<ConfigOptionInts>("filament_map", true)->values = std::vector<int>(filaments, 1);

    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2C 0.4 nozzle", true));
    CHECK(b.update_filament_routing_for_printer());
    CHECK(b.project_config.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values == std::vector<int>{ 0 });

    // A pin made on the H2C survives a nozzle size change of the same printer.
    b.project_config.option<ConfigOptionInts>("filament_side_pin", true)->values = { 2 };
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2C 0.6 nozzle", true));
    CHECK_FALSE(b.update_filament_routing_for_printer());
    CHECK(b.project_config.option<ConfigOptionInts>("filament_side_pin")->values == std::vector<int>{ 2 });
    b.project_config.option<ConfigOptionInts>("filament_side_pin", true)->values = { 0 };
}

// ---- 8. Owner report 2026-12-01: an H2D carrying a 0.8 and a 0.2 on the 0.4 printer preset ----------------------------

namespace {

// The H2D 0.4 printer and its 0.20 Standard process with this project's sizes.
PresetBundle &h2d_bundle(const std::vector<double> &sizes)
{
    PresetBundle &b = vendor_bundle("BBL");
    b.end_nozzle_tool_view();
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2D 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H2D", true));
    b.project_config.option<ConfigOptionStrings>("nozzle_process_presets", true)->values.clear();
    b.set_nozzle_diameter_override(sizes);
    b.update_compatible(PresetSelectCompatibleType::Never);
    return b;
}

bool print_listed(const PresetBundle &b, const std::string &name)
{
    const Preset *p = b.prints.find_preset(name, false);
    REQUIRE(p != nullptr);
    return p->is_compatible;
}

} // namespace

TEST_CASE("A mixed H2D plate lists the processes of its finest nozzle", "[NozzleToolProcess][PlateProcess][PresetBundle]")
{
    PresetBundle &b = h2d_bundle({ 0.8, 0.2 });
    CHECK(b.plate_process_nozzle() == Approx(0.2));
    CHECK(print_listed(b, "0.10mm Standard @BBL H2D 0.2 nozzle"));
    CHECK(print_listed(b, "0.08mm Extra Fine @BBL H2D 0.2 nozzle"));
    // Not the printer preset's 0.4 processes, nor the 0.8 nozzle's (that one is chosen on its chip).
    CHECK_FALSE(print_listed(b, "0.16mm Standard @BBL H2D"));
    CHECK_FALSE(print_listed(b, "0.08mm Extra Fine @BBL H2D"));
    CHECK_FALSE(print_listed(b, "0.40mm Standard @BBL H2D 0.8 nozzle"));
    // Nothing is reselected: the plate's 0.4 process stays selected and listed.
    CHECK(b.prints.get_selected_preset_name() == "0.20mm Standard @BBL H2D");
    CHECK(print_listed(b, "0.20mm Standard @BBL H2D"));
    // The 0.8 chip still lists the 0.8 processes.
    const std::vector<std::string> chip = b.nozzle_process_candidates(0);
    CHECK(std::find(chip.begin(), chip.end(), "0.40mm Standard @BBL H2D 0.8 nozzle") != chip.end());

    // One size again: the printer preset's list, untouched.
    h2d_bundle({ 0. });
    CHECK(b.plate_process_nozzle() == 0.);
    CHECK(print_listed(b, "0.16mm Standard @BBL H2D"));
    CHECK_FALSE(print_listed(b, "0.10mm Standard @BBL H2D 0.2 nozzle"));
    // Both 0.2 (owner bug 2026-12-14, was "the printer preset's list as well"): one size other than the preset's, so the Plate
    // lists the 0.2 processes too.
    h2d_bundle({ 0.2, 0.2 });
    CHECK(b.plate_process_nozzle() == Approx(0.2));
    CHECK(print_listed(b, "0.10mm Standard @BBL H2D 0.2 nozzle"));
    CHECK_FALSE(print_listed(b, "0.16mm Standard @BBL H2D"));
    h2d_bundle({ 0. });
}

TEST_CASE("Project nozzle sizes against the printer preset's: the size the Plate's processes are made for", "[NozzleOverride][PlateProcess]")
{
    // Owner bug 2026-12-14: one size on every nozzle other than the preset's counts as well as a mix.
    CHECK(project_plate_nozzle_size({ 0.4, 0.4 }, { 0.8, 0.8 }) == Approx(0.8));
    CHECK(project_plate_nozzle_size({ 0.4, 0.4 }, { 0.2, 0.2 }) == Approx(0.2));
    CHECK(project_plate_nozzle_size({ 0.4 }, { 0.8 }) == Approx(0.8)); // one extruder (H3C)
    // Mixed (owner report 2026-12-01): the finest, the preset's size included.
    CHECK(project_plate_nozzle_size({ 0.4, 0.4 }, { 0.8, 0.2 }) == Approx(0.2));
    CHECK(project_plate_nozzle_size({ 0.4, 0.4 }, { 0.4, 0.8 }) == Approx(0.4));
    CHECK(project_plate_nozzle_size({ 0.4, 0.4 }, { 0.8, 0.4 }) == Approx(0.4));
    // The preset's own size: its own list.
    CHECK(project_plate_nozzle_size({ 0.4, 0.4 }, { 0.4, 0.4 }) == 0.);
    CHECK(project_plate_nozzle_size({ 0.8, 0.8 }, { 0.8, 0.8 }) == 0.);
    // A preset cut for mixed sizes (U1 0.4+0.6) has processes of its own; nothing known: nothing.
    CHECK(project_plate_nozzle_size({ 0.4, 0.6 }, { 0.8, 0.8 }) == 0.);
    CHECK(project_plate_nozzle_size({}, { 0.8, 0.8 }) == 0.);
    CHECK(project_plate_nozzle_size({ 0.4, 0.4 }, {}) == 0.);
}

namespace {

// A BBL printer and Plate process with this project's sizes (no per-nozzle choices), as h2d_bundle.
PresetBundle &bbl_sized_bundle(const std::string &printer, const std::string &process, const std::vector<double> &sizes)
{
    PresetBundle &b = vendor_bundle("BBL");
    b.end_nozzle_tool_view();
    b.set_nozzle_diameter_override({ 0. });
    REQUIRE(b.printers.select_preset_by_name(printer, true));
    REQUIRE(b.prints.select_preset_by_name(process, true));
    b.project_config.option<ConfigOptionStrings>("nozzle_process_presets", true)->values.clear();
    b.set_nozzle_diameter_override(sizes);
    b.update_compatible(PresetSelectCompatibleType::Never);
    return b;
}

} // namespace

TEST_CASE("An H2D 0.4 preset set to two 0.8 nozzles lists the 0.8 processes on Plate", "[NozzleToolProcess][PlateProcess][PresetBundle]")
{
    // Owner bug 2026-12-14: both nozzles set back to 0.8 on the 0.4 printer preset (the variant did not follow), then "Use one
    // process": the Plate listed only the 0.4 processes.
    PresetBundle &b = h2d_bundle({ 0.8, 0.8 });
    (void)b.take_process_replacements();
    CHECK(b.plate_process_nozzle() == Approx(0.8));
    CHECK(print_listed(b, "0.40mm Standard @BBL H2D 0.8 nozzle"));
    CHECK(print_listed(b, "0.24mm Balanced Quality @BBL H2D 0.8 nozzle"));
    CHECK_FALSE(print_listed(b, "0.16mm Standard @BBL H2D"));
    CHECK_FALSE(print_listed(b, "0.10mm Standard @BBL H2D 0.2 nozzle"));
    // Nothing reselected by the list itself: the 0.4 process stays selected (and listed) until it is replaced.
    CHECK(b.prints.get_selected_preset_name() == "0.20mm Standard @BBL H2D");
    CHECK(print_listed(b, "0.20mm Standard @BBL H2D"));

    // "Use one process" (TabPrint::use_one_process) clears the choices, then replaces a Plate process of another size.
    b.clear_nozzle_processes();
    CHECK(b.replace_incompatible_plate_process());
    const std::string replaced = b.prints.get_selected_preset_name();
    CHECK(replaced.find("@BBL H2D 0.8 nozzle") != std::string::npos);
    const std::vector<PresetBundle::ProcessReplacement> r = b.take_process_replacements();
    REQUIRE(r.size() == 1);
    CHECK(r.front().extruder == -1);
    CHECK(r.front().made_for == Approx(0.4));
    CHECK(r.front().nozzle == Approx(0.8));
    // A 0.8 process picked on Plate stays selected whatever update_compatible is asked to do.
    REQUIRE(b.prints.select_preset_by_name("0.40mm Standard @BBL H2D 0.8 nozzle", true));
    for (PresetSelectCompatibleType mode : { PresetSelectCompatibleType::Never, PresetSelectCompatibleType::OnlyIfWasCompatible,
                                             PresetSelectCompatibleType::Always }) {
        b.update_compatible(mode);
        CHECK(b.prints.get_selected_preset_name() == "0.40mm Standard @BBL H2D 0.8 nozzle");
    }
    CHECK_FALSE(b.replace_incompatible_plate_process());
    // Both tools follow the Plate: no auto-picked process (the plate's is for their size).
    CHECK(b.auto_nozzle_process(0).empty());
    CHECK(b.auto_nozzle_process(1).empty());

    // 0.4 + 0.4 again: the preset's own list, nothing replaced.
    h2d_bundle({ 0.4, 0.4 });
    CHECK(b.plate_process_nozzle() == 0.);
    CHECK(print_listed(b, "0.16mm Standard @BBL H2D"));
    CHECK_FALSE(print_listed(b, "0.40mm Standard @BBL H2D 0.8 nozzle"));
    CHECK_FALSE(b.replace_incompatible_plate_process());

    // Mixed 0.4 + 0.8 (the existing design: the Plate is the finest nozzle's, the 0.8 gets its own process): the 0.4 list.
    h2d_bundle({ 0.4, 0.8 });
    CHECK(b.plate_process_nozzle() == Approx(0.4));
    CHECK(print_listed(b, "0.16mm Standard @BBL H2D"));
    CHECK_FALSE(print_listed(b, "0.40mm Standard @BBL H2D 0.8 nozzle"));
    CHECK_FALSE(b.replace_incompatible_plate_process());
    CHECK(b.auto_nozzle_process(1).find("@BBL H2D 0.8 nozzle") != std::string::npos);
    h2d_bundle({ 0. });
    (void)b.take_process_replacements();
}

TEST_CASE("H2C and H3C 0.4 presets set to 0.8 nozzles list the 0.8 processes; a single-nozzle printer is untouched",
          "[NozzleToolProcess][PlateProcess][PresetBundle]")
{
    {
        PresetBundle &b = bbl_sized_bundle("Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C", { 0.8, 0.8 });
        CHECK(b.plate_process_nozzle() == Approx(0.8));
        CHECK(print_listed(b, "0.40mm Standard @BBL H2C 0.8 nozzle"));
        CHECK_FALSE(print_listed(b, "0.16mm Standard @BBL H2C"));
        bbl_sized_bundle("Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C", { 0. });
        CHECK(b.plate_process_nozzle() == 0.);
        CHECK(print_listed(b, "0.16mm Standard @BBL H2C"));
    }
    {
        PresetBundle &b = bbl_sized_bundle("Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", { 0.8 });
        CHECK(b.plate_process_nozzle() == Approx(0.8));
        CHECK(print_listed(b, "0.40mm Standard @BBL H3C 0.8 nozzle"));
        CHECK_FALSE(print_listed(b, "0.16mm Standard @BBL H3C"));
        bbl_sized_bundle("Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", { 0. });
        CHECK(b.plate_process_nozzle() == 0.);
        CHECK(print_listed(b, "0.16mm Standard @BBL H3C"));
    }
    {
        // X1C (one nozzle, no per-nozzle processes): a project size of 0.8 leaves the preset's list and the Plate as they are.
        PresetBundle &b = bbl_sized_bundle("Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", { 0.8 });
        CHECK(b.plate_process_nozzle() == 0.);
        CHECK(print_listed(b, "0.20mm Standard @BBL X1C"));
        CHECK_FALSE(b.replace_incompatible_plate_process());
        CHECK(b.prints.get_selected_preset_name() == "0.20mm Standard @BBL X1C");
        bbl_sized_bundle("Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", { 0. });
    }
    h2d_bundle({ 0. });
    (void)vendor_bundle("BBL").take_process_replacements();
}

TEST_CASE("The finest nozzle's process picked on a mixed H2D Plate stays selected", "[NozzleToolProcess][PlateProcess][PresetBundle]")
{
    PresetBundle     &b    = h2d_bundle({ 0.8, 0.2 });
    const std::string fine = "0.10mm Standard @BBL H2D 0.2 nozzle";
    REQUIRE(b.prints.select_preset_by_name(fine, true));
    for (PresetSelectCompatibleType mode : { PresetSelectCompatibleType::Never, PresetSelectCompatibleType::OnlyIfWasCompatible,
                                             PresetSelectCompatibleType::Always }) {
        b.update_compatible(mode);
        CHECK(b.prints.get_selected_preset_name() == fine);
        CHECK(b.prints.get_selected_preset().is_compatible);
    }
    // Back to one size: the printer preset's own processes again (the 0.2 one is no longer kept).
    b.set_nozzle_diameter_override({ 0. });
    b.update_compatible(PresetSelectCompatibleType::Always);
    CHECK(b.prints.get_selected_preset_name() != fine);
    h2d_bundle({ 0. });
}

TEST_CASE("A mixed H2D's remembered sizes coming back refresh the Plate's process list", "[NozzleToolProcess][PlateProcess][PresetBundle]")
{
    // Owner hand test 2026-12-03: the Plate listed the 0.4 processes with a 0.2 one selected. The marks were set for the printer
    // before its remembered 0.8 + 0.2 came back (startup, a switch from another model), and nothing refreshed them.
    PresetBundle &b = h2d_bundle({ 0. });
    AppConfig     app;
    app.set("nozzle_diameter_override", "Bambu Lab H2D", "0.8,0.2");
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab X1 Carbon 0.4 nozzle", true));
    b.update_nozzle_diameter_override_for_printer(app);
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2D 0.4 nozzle", true));
    b.update_compatible(PresetSelectCompatibleType::Never); // as the Printer tab's switch does, before the sizes are back
    CHECK_FALSE(print_listed(b, "0.10mm Standard @BBL H2D 0.2 nozzle"));
    b.update_nozzle_diameter_override_for_printer(app);
    REQUIRE(b.plate_process_nozzle() == Approx(0.2));
    CHECK(print_listed(b, "0.10mm Standard @BBL H2D 0.2 nozzle"));
    CHECK(print_listed(b, "0.12mm Balanced Quality @BBL H2D 0.2 nozzle"));
    CHECK_FALSE(print_listed(b, "0.16mm Standard @BBL H2D"));
    b.set_nozzle_diameter_override({ 0. });
    h2d_bundle({ 0. });
}

TEST_CASE("A process made for another nozzle size is replaced by one of the same layer height", "[NozzleProcess][PlateProcess]")
{
    const std::vector<NozzleProcessCandidate> candidates = {
        { "0.08mm Extra Fine @BBL H2D 0.2 nozzle", 0.08, true },
        { "0.10mm Standard @BBL H2D 0.2 nozzle", 0.10, true },
        { "0.12mm Balanced Quality @BBL H2D 0.2 nozzle", 0.12, true },
        { "My 0.12 fine", 0.12, false },
        { "Another 0.12", 0.12, false },
    };
    // The same layer height, a user preset before a system one (then by name).
    CHECK(choose_process_replacement(candidates, 0.12, "0.10mm Standard @BBL H2D 0.2 nozzle") == "Another 0.12");
    std::vector<NozzleProcessCandidate> system_only(candidates.begin(), candidates.begin() + 3);
    CHECK(choose_process_replacement(system_only, 0.12, "0.10mm Standard @BBL H2D 0.2 nozzle") == "0.12mm Balanced Quality @BBL H2D 0.2 nozzle");
    CHECK(choose_process_replacement(system_only, 0.0801, "") == "0.08mm Extra Fine @BBL H2D 0.2 nozzle");
    // No such layer height: the nozzle's default process.
    CHECK(choose_process_replacement(candidates, 0.20, "0.10mm Standard @BBL H2D 0.2 nozzle") == "0.10mm Standard @BBL H2D 0.2 nozzle");
    // ... and without one listed, the automatic choice (system first, nearest layer height).
    CHECK(choose_process_replacement(candidates, 0.20, "Not a candidate") == "0.12mm Balanced Quality @BBL H2D 0.2 nozzle");
    CHECK(choose_process_replacement({}, 0.12, "0.10mm Standard @BBL H2D 0.2 nozzle").empty());
}

TEST_CASE("A mixed H2D project's 0.4 Plate process is replaced by one for the finest nozzle", "[NozzleToolProcess][PlateProcess][PresetBundle]")
{
    // Owner hand test 2026-12-03: a project saved with a 0.4 process on the Plate of a 0.8 + 0.2 H2D kept it selected.
    PresetBundle &b = h2d_bundle({ 0.8, 0.2 });
    (void)b.take_process_replacements();
    REQUIRE(b.prints.select_preset_by_name("0.12mm Fine @BBL H2D", true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    CHECK(b.replace_incompatible_plate_process());
    CHECK(b.prints.get_selected_preset_name() == "0.12mm Balanced Quality @BBL H2D 0.2 nozzle");
    std::vector<PresetBundle::ProcessReplacement> replaced = b.take_process_replacements();
    REQUIRE(replaced.size() == 1);
    CHECK(replaced.front().extruder == -1);
    CHECK(replaced.front().old_name == "0.12mm Fine @BBL H2D");
    CHECK(replaced.front().made_for == Approx(0.4));
    CHECK(replaced.front().nozzle == Approx(0.2));
    // Already for the finest nozzle: kept.
    CHECK_FALSE(b.replace_incompatible_plate_process());
    // No 0.2 process at 0.20 mm: the 0.2 variant's default process.
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H2D", true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    CHECK(b.replace_incompatible_plate_process());
    CHECK(b.prints.get_selected_preset_name() == "0.10mm Standard @BBL H2D 0.2 nozzle");
    (void)b.take_process_replacements();

    // One size: today's handling, nothing replaced.
    h2d_bundle({ 0. });
    CHECK_FALSE(b.replace_incompatible_plate_process());
    CHECK(b.prints.get_selected_preset_name() == "0.20mm Standard @BBL H2D");
    CHECK(b.take_process_replacements().empty());
}

TEST_CASE("The CLI takes the finest nozzle's process of a mixed project by printer name", "[NozzleOverride][PlateProcess]")
{
    const std::vector<std::string> fine_h2d = { "Bambu Lab H2D 0.2 nozzle" };
    const std::vector<std::string> std_h2d  = { "Bambu Lab H2D 0.4 nozzle" };
    CHECK(process_fits_finest_project_nozzle(fine_h2d, "Bambu Lab H2D 0.4 nozzle", { 0.8, 0.2 }));
    // Not the 0.8's, not another model's, not on a one-size project.
    CHECK_FALSE(process_fits_finest_project_nozzle({ "Bambu Lab H2D 0.8 nozzle" }, "Bambu Lab H2D 0.4 nozzle", { 0.8, 0.2 }));
    CHECK_FALSE(process_fits_finest_project_nozzle({ "Bambu Lab H2D Pro 0.2 nozzle" }, "Bambu Lab H2D 0.4 nozzle", { 0.8, 0.2 }));
    CHECK_FALSE(process_fits_finest_project_nozzle(fine_h2d, "Bambu Lab H2D 0.4 nozzle", { 0.4, 0.4 }));
    CHECK_FALSE(process_fits_finest_project_nozzle(std_h2d, "Bambu Lab H2D 0.4 nozzle", { 0.8, 0.2 }));
    // The U1 naming.
    CHECK(process_fits_finest_project_nozzle({ "Snapmaker U1 (0.2 nozzle)" }, "Snapmaker U1 (0.4 nozzle)", { 0.2, 0.4, 0.4, 0.6 }));
}

TEST_CASE("A mixed H2D plate's layer height is held to the finest nozzle's limits", "[NozzleToolProcess][PlateProcess][PresetBundle]")
{
    PresetBundle            &b       = h2d_bundle({ 0.8, 0.2 });
    const DynamicPrintConfig printer = b.printer_config_with_project_sizes();
    double                   lo = 0., hi = 0.;
    // Both nozzles print: the 0.2's limits (the 0.4 preset's 0.08 floor, its 0.28 ceiling scaled to 0.14).
    layer_height_limits_for_nozzles(printer, { 0, 1 }, lo, hi);
    CHECK(lo == Approx(0.08));
    CHECK(hi == Approx(0.14));
    // Only the 0.8 prints: its own, the ceiling scaled to 0.56 (0.1 or 0.08 is still allowed).
    layer_height_limits_for_nozzles(printer, { 0 }, lo, hi);
    CHECK(lo == Approx(0.08));
    CHECK(hi == Approx(0.56));
    // The printer preset alone (what the Process tab read before): the uniform 0.4's 0.08-0.28.
    layer_height_limits_for_nozzles(b.printers.get_edited_preset().config, { 0, 1 }, lo, hi);
    CHECK(hi == Approx(0.28));
    h2d_bundle({ 0. });
}


// ---- 9. Owner hand test 2026-12-02: the 0.8 printed the 0.2 plate's 0.1 mm first layer and it did not stick ----------------

namespace {

struct BedSlice
{
    std::string              gcode;
    std::vector<std::string> warnings;
    double                   first_layer { 0. };
};

// Review S8: the plate variants the live slab tests slice.
struct BedSliceOptions
{
    bool   fine_on_bed { false };      // the 0.2 block beside the 0.8 block on the bed (else on top of it)
    double base_height { 2. };         // height of the 0.8 block
    bool   tower { false };            // prime tower on
    bool   brim { false };             // a 3 mm outer brim
    bool   separate_objects { false }; // the 0.2 block is an object of its own
    bool   by_object { false };        // print by object
    bool   coarse_on_fine { false };   // a second 0.8 region (other wall count) from z 1 to 3, off the bed beside the others
    bool   floating_coarse { false };  // a 0.8 block from z 3 to 5 beside the others, held by support on the 0.8
    bool   low_overhang { false };     // two 0.8 blocks off the bed beside the others (from z 0.2 and z 1), support on Default
    bool   support_matching { false }; // support filament matching on
    bool   owner_eye { false };        // the owner's plate: a 10 mm 0.8 body with a 0.2 part inside it from z 5
    bool   single_filament { false };  // the 0.2 parts print on the 0.8's filament too (no 0.2 in use: the A/B control)
    bool   all_fine { false };         // the 0.8 parts print on the 0.2's filament too (no 0.8 in use: the A/B control)
    double sink { 0. };                // the object sunk this far through the bed
    double eye_z { 5. };               // where the owner's 0.2 part starts
    int    support_filament { -1 };    // floating_coarse: the support (and interface) filament, -1 = filament 1
    std::string support_style;         // support_style when set (tree_hybrid runs TreeSupport.cpp)
    std::string support_widths;        // nozzle_support_line_width when set (a per-nozzle process), one per filament
    double overhang_z { 1. };          // low_overhang: where the higher block starts
    std::string tower_brim;            // prime_tower_brim_width when set
    bool   uniform_04 { false };       // both nozzles 0.4 at the 0.4's 0.20 process (the single-diameter control)
};

// H2D 0.8 (filament 1, left map slot 1) + 0.2 (filament 2) at the 0.2's 0.10 process. A 20 mm block on filament 1; on top of
// it, or beside it on the bed, a 10 mm block on filament 2. First layer temperatures differ from the later ones (filament 1
// 230 then 220, filament 2 225 then 215) and the first layer acceleration is 500, so their switches show in the G-code.
BedSlice slice_h2d_08_02(const BedSliceOptions &opt)
{
    PresetBundle &b = vendor_bundle("BBL");
    b.end_nozzle_tool_view();
    prepare_h2d(b);
    if (opt.uniform_04) {
        b.set_nozzle_diameter_override({ 0. });
        REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H2D", true));
    } else {
        b.set_nozzle_diameter_override({ 0.8, 0.2 });
        REQUIRE(b.prints.select_preset_by_name("0.10mm Standard @BBL H2D 0.2 nozzle", true));
    }
    DynamicPrintConfig cfg = b.full_config();
    if (! opt.tower_brim.empty())
        cfg.set_deserialize_strict({ { "prime_tower_brim_width", opt.tower_brim } });
    cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "1,2" },
                                 { "enable_prime_tower", opt.tower ? "1" : "0" },
                                 { "enable_arc_fitting", "0" }, { "slow_down_for_layer_cooling", "0,0" },
                                 { "brim_type", opt.brim ? "outer_only" : "no_brim" }, { "brim_width", "3" },
                                 { "print_sequence", opt.by_object ? "by object" : "by layer" } });
    if (opt.floating_coarse) {
        const std::string support = std::to_string(opt.support_filament < 0 ? 1 : opt.support_filament);
        cfg.set_deserialize_strict({ { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "support_filament", support },
                                     { "support_interface_filament", support }, { "support_on_build_plate_only", "1" } });
    }
    if (! opt.support_style.empty())
        cfg.set_deserialize_strict({ { "support_type", "tree(auto)" }, { "support_style", opt.support_style } });
    if (! opt.support_widths.empty())
        cfg.set_deserialize_strict({ { "nozzle_support_line_width", opt.support_widths } });
    if (opt.low_overhang)
        cfg.set_deserialize_strict({ { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "support_filament", "0" },
                                     { "support_interface_filament", "0" }, { "support_on_build_plate_only", "1" } });
    if (opt.support_matching)
        cfg.set_deserialize_strict({ { "support_filament_matching", "1" } });
    // A first layer bed temperature that differs from the later one, so the switch shows in the G-code.
    for (const char *plate : { "hot_plate_temp", "textured_plate_temp", "cool_plate_temp", "eng_plate_temp", "supertack_plate_temp" }) {
        if (auto *later = cfg.option<ConfigOptionInts>(plate))
            later->values.assign(later->values.size(), 55);
        if (auto *first = cfg.option<ConfigOptionInts>(std::string(plate) + "_initial_layer"))
            first->values.assign(first->values.size(), 65);
    }
    // The filament options hold one value per filament and extruder variant, filament 1's values first.
    if (auto *t = cfg.option<ConfigOptionInts>("nozzle_temperature"))
        for (size_t i = 0; i < t->values.size(); ++ i)
            t->values[i] = 2 * i < t->values.size() ? 220 : 215;
    if (auto *t = cfg.option<ConfigOptionInts>("nozzle_temperature_initial_layer"))
        for (size_t i = 0; i < t->values.size(); ++ i)
            t->values[i] = 2 * i < t->values.size() ? 230 : 225;
    // A tower in reach of both nozzles, clear of the objects.
    for (const char *key : { "wipe_tower_x", "wipe_tower_y" })
        if (auto *pos = cfg.option<ConfigOptionFloats>(key))
            pos->values.assign(pos->values.size(), 220.);
    if (auto *a = cfg.option<ConfigOptionFloats>("initial_layer_acceleration"))
        a->values.assign(a->values.size(), 500.);

    Model model;
    // add_volume() centres a mesh and keeps its place through the volume offset, so heights come from the placed volumes.
    auto place = [](ModelVolume *v, double x, double y, double z_min) {
        const double mesh_min = v->mesh().bounding_box().min.z();
        v->set_offset(Vec3d(x, y, z_min - mesh_min));
    };
    auto block = [](float sx, float sy, float sz) {
        TriangleMesh m = Test::mesh(Test::TestMesh::cube_20x20x20);
        m.scale(Vec3f(sx / 20.f, sy / 20.f, sz / 20.f));
        return m;
    };
    auto finish = [&opt](ModelObject *object, double x, double y) {
        object->config.set("extruder", 1);
        object->add_instance();
        object->center_around_origin(false);
        object->instances.front()->set_offset(Vec3d(x, y, 0.));
        object->ensure_on_bed();
        if (opt.sink > 0.)
            object->instances.front()->set_offset(Z, object->instances.front()->get_offset(Z) - opt.sink);
        if (opt.single_filament || opt.all_fine)
            for (ModelVolume *v : object->volumes)
                v->config.set("extruder", opt.all_fine ? 2 : 1);
    };
    ModelObject *object = model.add_object();
    object->name        = "base";
    if (opt.owner_eye) {
        ModelVolume *body = object->add_volume(block(20.f, 20.f, 10.f));
        body->config.set("extruder", 1);
        place(body, 0., 0., 0.);
        ModelVolume *eye = object->add_volume(block(6.f, 6.f, 3.f));
        eye->config.set("extruder", 2);
        place(eye, 0., 0., opt.eye_z);
        finish(object, 150., 150.);
    } else {
        ModelVolume *base = object->add_volume(block(20.f, 20.f, float(opt.base_height)));
        base->config.set("extruder", 1);
        place(base, 0., 0., 0.);
        ModelObject *fine_object = object;
        if (opt.separate_objects) {
            fine_object       = model.add_object();
            fine_object->name = "fine";
        }
        ModelVolume *fine = fine_object->add_volume(block(10.f, 10.f, 2.f));
        fine->config.set("extruder", 2);
        if (opt.separate_objects)
            place(fine, 0., 0., 0.);
        else
            place(fine, opt.fine_on_bed ? 30. : 5., opt.fine_on_bed ? 0. : 5., opt.fine_on_bed ? 0. : opt.base_height);
        if (opt.coarse_on_fine) {
            // Another wall count makes it a region of its own on the same 0.8 filament.
            ModelVolume *cap = fine_object->add_volume(block(10.f, 10.f, 2.f));
            cap->config.set("extruder", 1);
            cap->config.set("wall_loops", 3);
            place(cap, opt.separate_objects ? -20. : -30., 0., 1.);
        }
        if (opt.floating_coarse) {
            ModelVolume *floating = object->add_volume(block(10.f, 10.f, 2.f));
            floating->config.set("extruder", 1);
            place(floating, -30., 0., 3.);
        }
        if (opt.low_overhang) {
            // One just above the bed, so its support contact lies on the bed inside the 0.8's slab (plate 4), and one
            // higher up with a whole support column under it.
            ModelVolume *low = object->add_volume(block(10.f, 10.f, 2.f));
            low->config.set("extruder", 1);
            place(low, -30., 0., 0.2);
            ModelVolume *high = object->add_volume(block(10.f, 10.f, 2.f));
            high->config.set("extruder", 1);
            place(high, -30., 25., opt.overhang_z);
        }
        finish(object, 150., 150.);
        if (opt.separate_objects)
            // By object, clear of the printer's extruder clearance.
            finish(fine_object, opt.by_object ? 260. : 185., 150.);
    }
    Print print;
    print.is_BBL_printer() = true;
    print.set_status_silent();
    print.apply(model, cfg);
    BedSlice out;
    std::vector<StringObjectException> warnings;
    print.validate(&warnings);
    for (const StringObjectException &w : warnings)
        out.warnings.push_back(w.string);
    out.first_layer = print.config().initial_layer_print_height.value;
    out.gcode       = Test::gcode(print);
    // The planner's slicing warnings (review S5, S6).
    for (const PrintObject *po : print.objects())
        for (PrintObjectStep step : { posPerimeters, posInfill })
            for (const PrintStateBase::Warning &w : po->step_state_with_warnings(step).warnings)
                out.warnings.push_back(w.message);
    b.set_nozzle_diameter_override({ 0. });
    return out;
}

BedSlice slice_h2d_08_02(bool fine_on_bed, double base_height = 2.)
{
    BedSliceOptions opt;
    opt.fine_on_bed = fine_on_bed;
    opt.base_height = base_height;
    return slice_h2d_08_02(opt);
}

// Review N7: a dump file name of its own, as the test executables run in parallel.
std::string dump_gcode(const std::string &gcode, const char *stem)
{
    const boost::filesystem::path dump = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path(std::string(stem) + "_%%%%%%%%.gcode");
    boost::nowide::ofstream os(dump.string());
    os << gcode;
    return dump.string();
}

// Review S8: every extruding move with what the tests ask of it.
struct SlabMove
{
    int         tool { 0 };
    int         layer { -1 };
    double      height { 0. };
    int         accel { 0 };
    double      width { 0. };
    int         fan { 0 };
    bool        tower { false };
    std::string feature;
    double      x { 0. }, y { 0. };
};
std::vector<SlabMove> slab_moves(const std::string &gcode)
{
    std::vector<SlabMove> out;
    std::istringstream    in(gcode);
    std::string           line;
    SlabMove              cur;
    bool                  in_cfg = false;
    static const std::regex t_re(R"(^T([0-9]+)\b)"), x_re(R"(\bX(-?[0-9.]+))"), y_re(R"(\bY(-?[0-9.]+))"),
        e_re(R"(\bE[0-9.])"), a_re(R"(^M204 S([0-9.]+))");
    while (std::getline(in, line)) {
        if (line.rfind("; CONFIG_BLOCK_START", 0) == 0) in_cfg = true;
        if (line.rfind("; CONFIG_BLOCK_END", 0) == 0) { in_cfg = false; continue; }
        if (in_cfg) continue;
        std::smatch m;
        if (line.rfind("; CHANGE_LAYER", 0) == 0) { ++ cur.layer; cur.feature.clear(); continue; }
        if (line.rfind("; FEATURE: ", 0) == 0) { cur.feature = line.substr(11); continue; }
        if (line.rfind("; WIPE_TOWER_START", 0) == 0) { cur.tower = true; continue; }
        if (line.rfind("; WIPE_TOWER_END", 0) == 0) { cur.tower = false; continue; }
        if (line.rfind("; LAYER_HEIGHT: ", 0) == 0) { cur.height = std::stod(line.substr(16)); continue; }
        if (line.rfind("; LINE_WIDTH: ", 0) == 0) { cur.width = std::stod(line.substr(14)); continue; }
        // The part cooling fan (M106 without P, or P1).
        if (line.rfind("M106 S", 0) == 0 || line.rfind("M106 P1 S", 0) == 0) { cur.fan = std::stoi(line.substr(line.find('S') + 1)); continue; }
        if (line.rfind("M107", 0) == 0) { cur.fan = 0; continue; }
        if (line.rfind("M620 S", 0) == 0) { cur.feature.clear(); continue; }
        if (std::regex_search(line, m, a_re)) { cur.accel = int(std::stod(m[1].str())); continue; }
        if (std::regex_search(line, m, t_re) && std::stoi(m[1].str()) < 16) { cur.tool = std::stoi(m[1].str()); cur.feature.clear(); continue; }
        if (line.rfind("G1", 0) != 0 && line.rfind("G2", 0) != 0 && line.rfind("G3", 0) != 0) continue;
        if (std::regex_search(line, m, x_re)) cur.x = std::stod(m[1].str());
        if (std::regex_search(line, m, y_re)) cur.y = std::stod(m[1].str());
        // An unretract (G1 E only) is not a move of the feature that follows it.
        if (cur.layer >= 0 && std::regex_search(line, e_re) && (std::regex_search(line, x_re) || std::regex_search(line, y_re)))
            out.push_back(cur);
    }
    return out;
}

// The layer of the first nozzle temperature command (M104 / M109 S, or a tool change's M620.10 P) holding `value`.
int first_layer_with_temperature(const std::string &gcode, int value)
{
    std::istringstream in(gcode);
    std::string        line;
    int                layer = -1;
    bool               in_cfg = false;
    const std::regex   s_re("^M10[49] .*S" + std::to_string(value) + "\\b"), p_re("^M620\\.10 .*P" + std::to_string(value) + "\\b");
    while (std::getline(in, line)) {
        if (line.rfind("; CONFIG_BLOCK_START", 0) == 0) in_cfg = true;
        if (line.rfind("; CONFIG_BLOCK_END", 0) == 0) { in_cfg = false; continue; }
        if (in_cfg) continue;
        if (line.rfind("; CHANGE_LAYER", 0) == 0) { ++ layer; continue; }
        // The H2D's idle nozzle pre-heat aims at the filament's later temperature on any layer (Bambu Studio parity); the
        // tool change then sets the one it prints at.
        if (line.find(";Multi extruder pre") != std::string::npos)
            continue;
        if (layer >= 0 && (std::regex_search(line, s_re) || std::regex_search(line, p_re)))
            return layer;
    }
    return -1;
}

// Per tool, the (layer height, F) of every extruding move of a print feature, with the layer number it is on. Moves of the
// tool change macro (its purge) are not a feature and are skipped.
struct ToolMove { int layer; double height; int feed; };
std::map<int, std::vector<ToolMove>> moves_per_tool(const std::string &gcode)
{
    std::map<int, std::vector<ToolMove>> out;
    std::istringstream                   in(gcode);
    std::string                          line;
    int                                  tool = 0, feed = 0, layer = -1;
    double                               height = 0.;
    bool                                 in_cfg = false, in_feature = false;
    static const std::regex t_re(R"(^T([0-9]+)\b)"), f_re(R"(\bF([0-9.]+))"), e_re(R"(\bE[0-9.])"), h_re(R"(^; LAYER_HEIGHT: ([0-9.]+))");
    while (std::getline(in, line)) {
        if (line.rfind("; CONFIG_BLOCK_START", 0) == 0) in_cfg = true;
        if (line.rfind("; CONFIG_BLOCK_END", 0) == 0) { in_cfg = false; continue; }
        if (in_cfg) continue;
        std::smatch m;
        if (line.rfind("; CHANGE_LAYER", 0) == 0) { ++ layer; in_feature = false; continue; }
        if (line.rfind("; FEATURE:", 0) == 0) { in_feature = true; continue; }
        if (line.rfind("M620 S", 0) == 0) { in_feature = false; continue; }
        if (std::regex_search(line, m, h_re)) { height = std::stod(m[1].str()); continue; }
        if (std::regex_search(line, m, t_re) && std::stoi(m[1].str()) < 16) { tool = std::stoi(m[1].str()); in_feature = false; continue; }
        if (line.rfind("G1", 0) != 0) continue;
        if (std::regex_search(line, m, f_re)) feed = int(std::stod(m[1].str()));
        if (layer >= 0 && in_feature && std::regex_search(line, e_re)) out[tool].push_back({ layer, height, feed });
    }
    return out;
}

bool any_has(const std::vector<std::string> &messages, const std::string &text)
{
    return std::any_of(messages.begin(), messages.end(), [&text](const std::string &m) { return m.find(text) != std::string::npos; });
}

} // namespace

TEST_CASE("Only the 0.8 on the bed: the first layer is sized for it and keeps the first layer settings",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    const BedSlice slice = slice_h2d_08_02(false);
    INFO(slice.gcode.substr(0, 400));
    CHECK_THAT(slice.first_layer, Catch::Matchers::WithinAbs(0.4, 1e-6));
    CHECK(any_has(slice.warnings, "The first layer prints at 0.4 mm instead of 0.1 mm: only the 0.8 mm nozzle prints on the bed"));
    const auto moves = moves_per_tool(slice.gcode);
    REQUIRE(moves.count(0));
    REQUIRE(moves.count(1));
    // Every 0.8 extrusion is inside its range (0.16-0.56), the first layer included.
    double thinnest = 1.;
    int    first_feed_max = 0, later_feed_max = 0;
    for (const ToolMove &mv : moves.at(0)) {
        thinnest = std::min(thinnest, mv.height);
        (mv.layer == 0 ? first_feed_max : later_feed_max) = std::max(mv.layer == 0 ? first_feed_max : later_feed_max, mv.feed);
    }
    if (thinnest < 0.16 - EPSILON) {
        const std::string dump = dump_gcode(slice.gcode, "mixed_bed_first_layer");
        for (const ToolMove &mv : moves.at(0))
            if (mv.height < 0.16 - EPSILON) {
                INFO("0.8 at height " << mv.height << " on layer " << mv.layer << "; G-code in " << dump);
                CHECK(mv.height >= 0.16 - EPSILON);
                break;
            }
    }
    // Layer 0 is the 0.8's and runs at the (slower) first layer speeds.
    CHECK(moves.at(0).front().layer == 0);
    CHECK_THAT(moves.at(0).front().height, Catch::Matchers::WithinAbs(0.4, 1e-6));
    CHECK(first_feed_max < later_feed_max);
    // The 0.2 starts above the first layer.
    CHECK(moves.at(1).front().layer > 0);
}

TEST_CASE("Both nozzles on the bed: the 0.8 prints a first slab with the first layer settings, the 0.2 its first layer",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    using Catch::Matchers::WithinAbs;
    const BedSlice slice = slice_h2d_08_02(true);
    INFO("G-code in " << dump_gcode(slice.gcode, "mixed_bed_slab"));
    // The plate's first layer stays the 0.2's, and no warning: the slab covers the 0.8.
    CHECK_THAT(slice.first_layer, WithinAbs(0.1, 1e-6));
    CHECK_FALSE(any_has(slice.warnings, "first layer with a 0.8 mm nozzle"));
    CHECK_FALSE(any_has(slice.warnings, "The first layer prints at"));
    const auto moves = moves_per_tool(slice.gcode);
    REQUIRE(moves.count(0));
    REQUIRE(moves.count(1));
    // The 0.2 prints layer 0 at 0.1.
    CHECK(moves.at(1).front().layer == 0);
    CHECK_THAT(moves.at(1).front().height, Catch::Matchers::WithinAbs(0.1, 1e-6));
    // The 0.8 first extrudes the slab: 0.4 mm (4 x 0.1, half its diameter) on layer 3, nothing thinner anywhere.
    const ToolMove &slab = moves.at(0).front();
    CHECK(slab.layer == 3);
    CHECK_THAT(slab.height, Catch::Matchers::WithinAbs(0.4, 1e-6));
    int slab_feed_max = 0, later_feed_max = 0;
    double thinnest = 1.;
    for (const ToolMove &mv : moves.at(0)) {
        thinnest = std::min(thinnest, mv.height);
        (mv.layer == slab.layer ? slab_feed_max : later_feed_max) =
            std::max(mv.layer == slab.layer ? slab_feed_max : later_feed_max, mv.feed);
    }
    CHECK(thinnest >= 0.16 - EPSILON);
    // The slab fills as the bottom surface, like a first layer: no internal infill types on the 0.8's slab layer.
    {
        std::istringstream in(slice.gcode);
        std::string        line, feature;
        int                layer = -1, tool = -1;
        std::set<std::string> slab_features;
        while (std::getline(in, line)) {
            if (line.rfind("; CHANGE_LAYER", 0) == 0) ++ layer;
            else if (line.rfind("; FEATURE: ", 0) == 0) feature = line.substr(11);
            // The tool change macro's purge is not a feature: forget the last one until the next feature starts.
            else if (line.size() > 1 && line[0] == 'T' && std::isdigit((unsigned char) line[1])) { tool = std::atoi(line.c_str() + 1); feature.clear(); }
            else if (line.rfind("M620 S", 0) == 0) feature.clear();
            else if (layer == slab.layer && ! feature.empty() && tool == 0 && line.rfind("G1", 0) == 0 && line.find(" E") != std::string::npos)
                slab_features.insert(feature);
        }
        CHECK(slab_features.count("Bottom surface") == 1);
        CHECK(slab_features.count("Internal solid infill") == 0);
        CHECK(slab_features.count("Sparse infill") == 0);
    }
    // The slab runs at the first layer speeds.
    CHECK(slab_feed_max < later_feed_max);
    // Review S8: and at the first layer acceleration (500), which the 0.8 leaves above its slab.
    {
        bool slab_seen = false, later_other = false;
        for (const SlabMove &mv : slab_moves(slice.gcode)) {
            if (mv.tool != 0 || mv.tower || mv.feature.empty())
                continue;
            if (mv.layer == slab.layer) {
                slab_seen = true;
                INFO("slab move on layer " << mv.layer << " " << mv.feature);
                CHECK(mv.accel == 500);
            } else if (mv.layer > slab.layer && mv.accel != 500)
                later_other = true;
        }
        CHECK(slab_seen);
        CHECK(later_other);
    }
    // Review S8: the 0.8's filament keeps its first layer nozzle temperature (230) through its slab: its later temperature
    // (220) is first asked for above the slab. The 0.2's (215) comes from layer 1 on.
    {
        const int later_08 = first_layer_with_temperature(slice.gcode, 220);
        CHECK(later_08 > slab.layer);
        const int later_02 = first_layer_with_temperature(slice.gcode, 215);
        CHECK(later_02 >= 1);
        CHECK(later_02 <= slab.layer);
    }
    // The bed keeps its first layer temperature (65) until the slab is down, then goes to 55.
    std::istringstream in(slice.gcode);
    std::string        line;
    int                layer = -1, bed_switch_layer = -1;
    while (std::getline(in, line)) {
        if (line.rfind("; CHANGE_LAYER", 0) == 0)
            ++ layer;
        else if (layer >= 0 && bed_switch_layer < 0 && line.rfind("M140 S55", 0) == 0)
            bed_switch_layer = layer;
    }
    CHECK(bed_switch_layer == slab.layer + 1);
}

TEST_CASE("Both nozzles on the bed: a 0.8 part shorter than half its diameter prints one slab of its own height",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    // A 0.2 mm block on the 0.8 beside the 0.2's cube: the slab stops at the block's top (two 0.1 layers) instead of
    // growing it to 0.4.
    const BedSlice slice = slice_h2d_08_02(true, 0.2);
    CHECK_THAT(slice.first_layer, Catch::Matchers::WithinAbs(0.1, 1e-6));
    const auto moves = moves_per_tool(slice.gcode);
    REQUIRE(moves.count(0));
    for (const ToolMove &mv : moves.at(0)) {
        CHECK(mv.layer == 1);
        CHECK_THAT(mv.height, Catch::Matchers::WithinAbs(0.2, 1e-6));
    }
}

TEST_CASE("The bed slab is the whole number of layers nearest half the nozzle, inside its range", "[AdaptiveLayerMerge][FirstLayer]")
{
    const std::vector<double> at_01(20, 0.1);
    // 0.8 at 0.1: 4 layers, 0.4 mm.
    CHECK(adaptive_first_slab_top(at_01, 0.8, adaptive_layer_height_range(0.8)) == 3);
    // 0.8 at 0.08: 5 layers, 0.4 mm.
    CHECK(adaptive_first_slab_top(std::vector<double>(20, 0.08), 0.8, adaptive_layer_height_range(0.8)) == 4);
    // A first layer the nozzle can print as it is: no slab.
    std::vector<double> first_02 = at_01;
    first_02.front() = 0.2;
    CHECK(adaptive_first_slab_top(first_02, 0.8, adaptive_layer_height_range(0.8)) == 0);
    // Too few layers to reach the range: no slab.
    CHECK(adaptive_first_slab_top({ 0.05, 0.05 }, 0.8, adaptive_layer_height_range(0.8)) == 0);
    // The ladder: the slab [0, 3] first, then bands from layer 4 up.
    const std::vector<AdaptiveLayerBand> bands = build_adaptive_layer_ladder(at_01, 4, adaptive_layer_height_range(0.8), {}, 3);
    REQUIRE(bands.size() >= 2);
    CHECK(bands[0].bottom_idx == 0);
    CHECK(bands[0].top_idx == 3);
    CHECK_THAT(bands[0].merged_height, Catch::Matchers::WithinAbs(0.4, 1e-6));
    CHECK(bands[1].bottom_idx == 4);
    // Without a slab the ladder starts on layer 1 as before.
    CHECK(build_adaptive_layer_ladder(at_01, 4, adaptive_layer_height_range(0.8)).front().bottom_idx == 1);
    // Review S4: a region of the same nozzle with a shorter slab, or none, keeps the nozzle's ladder above its slab.
    const std::vector<AdaptiveLayerBand> capped = build_adaptive_layer_ladder(at_01, 4, adaptive_layer_height_range(0.8), {}, 1, 3);
    REQUIRE(capped.size() >= 2);
    CHECK(capped[0].top_idx == 1);
    CHECK(capped[1].bottom_idx == 4);
    const std::vector<AdaptiveLayerBand> off_bed = build_adaptive_layer_ladder(at_01, 4, adaptive_layer_height_range(0.8), {}, 0, 3);
    REQUIRE_FALSE(off_bed.empty());
    CHECK(off_bed.front().bottom_idx == 4);
}

// ---- Review S8 (2026-12-02): the bed slab with a tower, a brim, two objects, support, by object, the owner's plate -----------

TEST_CASE("Two objects with a tower and a brim: the all-slab object keeps its brim, the 0.8 joins the tower at its slab",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    BedSliceOptions opt;
    opt.separate_objects = true;
    opt.tower            = true;
    opt.brim             = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    INFO("G-code in " << dump_gcode(slice.gcode, "mixed_bed_slab_tower"));
    CHECK_THAT(slice.first_layer, Catch::Matchers::WithinAbs(0.1, 1e-6));
    const std::vector<SlabMove> moves = slab_moves(slice.gcode);
    // S1: the 0.8 object (x 140-160) prints nothing on layer 0 and still gets its brim, left of it; the 0.2 object
    // (x 180-190) gets its own.
    bool brim_08 = false, brim_02 = false;
    for (const SlabMove &mv : moves)
        if (mv.feature == "Brim" && mv.layer == 0) {
            brim_08 = brim_08 || mv.x < 140.;
            brim_02 = brim_02 || mv.x > 190.;
        }
    CHECK(brim_08);
    CHECK(brim_02);
    // The 0.8 extrudes nothing thinner than its range, in the tower or out of it, and nothing in the tower below its slab.
    int    first_tower_08 = -1, first_object_08 = -1;
    double thinnest_tower_08 = 1.;
    for (const SlabMove &mv : moves) {
        if (mv.tool != 0)
            continue;
        if (mv.tower) {
            thinnest_tower_08 = std::min(thinnest_tower_08, mv.height);
            if (first_tower_08 < 0)
                first_tower_08 = mv.layer;
        }
        if (! mv.tower && ! mv.feature.empty() && first_object_08 < 0)
            first_object_08 = mv.layer;
    }
    CHECK(first_object_08 == 3);
    // Option B (owner 2026-12-02): the slab tower, the 0.8's first tower layer is its slab.
    CHECK(first_tower_08 == 3);
    // ... and every tower layer it prints is a slab: its purge merges, none at 0.1.
    CHECK(thinnest_tower_08 >= 0.16 - EPSILON);
}

TEST_CASE("One ladder per nozzle: a 0.8 region that starts above the bed takes the band tops of the 0.8's slab",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    // The 0.8 block and the 0.2 block on the bed (both 2 mm), a 0.8 block of another wall count from z 1 to 3 beside them.
    // With the slab on layers 0-3 and four 0.1 layers a band, every 0.8 extrusion up to z 2 is on layer 3, 7, 11 ... 19,
    // the floating block's too (its own ladder would put it on 12, 16 ...). Above z 2 only the 0.8 is left.
    BedSliceOptions opt;
    opt.fine_on_bed    = true;
    opt.coarse_on_fine = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    INFO("G-code in " << dump_gcode(slice.gcode, "mixed_bed_slab_ladder"));
    std::set<int> layers_08, floating_08;
    for (const SlabMove &mv : slab_moves(slice.gcode))
        if (mv.tool == 0 && ! mv.feature.empty() && ! mv.tower) {
            layers_08.insert(mv.layer);
            if (mv.x < 130.)
                floating_08.insert(mv.layer);
        }
    REQUIRE_FALSE(layers_08.empty());
    CHECK(*layers_08.begin() == 3);
    CHECK(*layers_08.rbegin() > 20);
    // The floating block prints below z 2 (layers 10-19).
    CHECK(std::any_of(floating_08.begin(), floating_08.end(), [](int layer) { return layer >= 10 && layer <= 19; }));
    for (int layer : layers_08)
        if (layer <= 19) {
            INFO("0.8 extrudes on layer " << layer);
            CHECK(layer % 4 == 3);
        }
}

TEST_CASE("One ladder per nozzle for the plate: a 0.8 part above the bed in another object takes the same band tops",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    // Re-review R2. Object "base" has the 0.8 on the bed (slab on layers 0-3); object "fine" has the 0.2 on the bed and a
    // 0.8 block from z 1 to 3 beside it, its 0.8 never on the bed. Printed by layer, the 0.8 visits only layers 3, 7 ... 19
    // up to z 2, the second object's block included (its own ladder would add 12, 16 ...).
    BedSliceOptions opt;
    opt.separate_objects = true;
    opt.coarse_on_fine   = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    INFO("G-code in " << dump_gcode(slice.gcode, "mixed_bed_slab_plate_ladder"));
    std::set<int> layers_08, floating_08;
    for (const SlabMove &mv : slab_moves(slice.gcode))
        if (mv.tool == 0 && ! mv.feature.empty() && ! mv.tower) {
            layers_08.insert(mv.layer);
            if (mv.x > 165. && mv.x < 182.)
                floating_08.insert(mv.layer);
        }
    REQUIRE_FALSE(layers_08.empty());
    CHECK(*layers_08.begin() == 3);
    CHECK(std::any_of(floating_08.begin(), floating_08.end(), [](int layer) { return layer >= 10 && layer <= 19; }));
    for (int layer : layers_08)
        if (layer <= 19) {
            INFO("0.8 extrudes on layer " << layer);
            CHECK(layer % 4 == 3);
        }
}

TEST_CASE("Support printed by the 0.8 gets a bed slab on the walls' band tops", "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    // A 0.8 block from z 3 to 5 beside the others, held by support on the 0.8 (owner D3).
    BedSliceOptions opt;
    opt.fine_on_bed     = true;
    opt.floating_coarse = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    INFO("G-code in " << dump_gcode(slice.gcode, "mixed_bed_slab_support"));
    // The support base merges from the bed up. The interface right under the block (z 2.9) keeps the base layer height
    // against the object, as the support plan always did, so only the base is checked.
    int    first_support = -1;
    double thinnest      = 1.;
    std::set<int> thin_layers;
    for (const SlabMove &mv : slab_moves(slice.gcode))
        if (mv.tool == 0 && ! mv.tower && mv.feature == "Support") {
            if (first_support < 0)
                first_support = mv.layer;
            thinnest = std::min(thinnest, mv.height);
            if (mv.height < 0.16 - EPSILON)
                thin_layers.insert(mv.layer);
        }
    REQUIRE(first_support >= 0);
    CHECK(first_support == 3);
    std::string thin;
    for (int layer : thin_layers)
        thin += " " + std::to_string(layer);
    INFO("thin 0.8 support on layers" << thin);
    CHECK(thinnest >= 0.16 - EPSILON);
}

// Owner hand test 2026-12-03 (plate 4, H2D 0.8 + 0.2, support on Default): with nothing of the 0.2 on the bed, the plate's
// first layer stayed the 0.2's 0.1 mm, so the 0.8 object printed nothing on layer 1 (the printer's first layer) and started
// on a slab on layer 2; the support's first layer was the 0.2 process's 0.25 mm under the 0.8. Now the first layer is the
// 0.8's own (Bambu's 0.4 mm for a 0.8): the object, its support and the prime tower all print on layer 1, on the bed.
TEST_CASE("No fine nozzle on the bed: support on Default, the 0.8's object and the prime tower print layer 1 at the 0.8's height",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    BedSliceOptions opt;
    opt.low_overhang = true;
    opt.tower        = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    INFO("G-code in " << dump_gcode(slice.gcode, "mixed_bed_first_layer_default_support"));
    CHECK(slice.first_layer == Approx(0.4));
    bool   object_08 = false, support_08 = false, tower_08 = false, fine = false;
    double thinnest = 1., thickest = 0., support_width = 0.;
    for (const SlabMove &mv : slab_moves(slice.gcode))
        if (mv.layer == 0) {
            fine     |= mv.tool == 1;
            tower_08 |= mv.tower && mv.tool == 0;
            thinnest  = std::min(thinnest, mv.height);
            thickest  = std::max(thickest, mv.height);
            if (mv.tool == 0 && ! mv.tower) {
                object_08 |= mv.feature.find("wall") != std::string::npos || mv.feature.find("surface") != std::string::npos;
                if (mv.feature.find("Support") != std::string::npos) {
                    support_08    = true;
                    support_width = std::max(support_width, mv.width);
                }
            }
        }
    CHECK(object_08);
    // The support column under the higher block reaches the bed and prints on layer 1, at the 0.8's first-layer width.
    CHECK(support_08);
    CHECK(support_width >= 0.6);
    CHECK(tower_08);
    CHECK_FALSE(fine);
    CHECK(thinnest == Approx(0.4));
    CHECK(thickest == Approx(0.4));
    for (const std::string &w : slice.warnings)
        CHECK(w.find("prints nothing on the first layer") == std::string::npos);
}

// Owner hand test 2026-12-03 (plate 4, 7h9m slice): on a plate whose first layer was raised for the 0.8, the prime tower
// laid every line at the 0.2's 0.25 mm, also where the 0.8 printed it. Each tool now lays its tower lines (first layer,
// walls, brim, sparse fill and purge) at its own width, as Bambu Studio's filament_perimeter_width(tool).
TEST_CASE("Raised first layer: each tool prints the prime tower at its own line width", "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    BedSliceOptions opt;
    opt.low_overhang = true;
    opt.tower        = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    INFO("G-code in " << dump_gcode(slice.gcode, "mixed_raised_tower_widths"));
    REQUIRE(slice.first_layer == Approx(0.4));
    // Per tool: tower moves at its own width (0.8: 1.0 mm; 0.2: 0.25 mm), and none at the other nozzle's. A band the 0.8
    // tops up under the 0.2's next purge rows keeps that row pitch (0.375 mm, review #1072 (d)), and nozzle change lines
    // have their own width, so the own width is the majority, not every move.
    int    moves_08 = 0, own_08 = 0, thin_08 = 0, first_layer_08 = 0, first_layer_08_own = 0;
    int    moves_02 = 0, own_02 = 0, wide_02 = 0;
    for (const SlabMove &mv : slab_moves(slice.gcode))
        if (mv.tower && mv.width > 0.) {
            if (mv.tool == 0) {
                ++ moves_08;
                own_08  += mv.width > 0.9 && mv.width < 1.1;
                thin_08 += mv.width < 0.3;
                if (mv.layer == 0) {
                    ++ first_layer_08;
                    first_layer_08_own += mv.width > 0.9;
                }
            } else if (mv.tool == 1) {
                ++ moves_02;
                own_02  += std::abs(mv.width - 0.25) < 0.02;
                wide_02 += mv.width > 0.8;
            }
        }
    REQUIRE(moves_08 > 0);
    REQUIRE(moves_02 > 0);
    // The tower's first layer is the 0.8's, on the bed, at its own width.
    CHECK(first_layer_08 > 0);
    CHECK(first_layer_08_own == first_layer_08);
    CHECK(own_08 * 10 >= moves_08 * 8);
    CHECK(thin_08 == 0);
    CHECK(own_02 * 10 >= moves_02 * 8);
    CHECK(wide_02 == 0);
}

namespace {

// The prime tower's X extent and its extrusion widths on one layer.
struct TowerLayer
{
    double           min_x { 1e9 }, max_x { -1e9 };
    std::set<double> widths;
    bool             any() const { return max_x >= min_x; }
};
TowerLayer tower_layer(const std::vector<SlabMove> &moves, int layer)
{
    TowerLayer out;
    for (const SlabMove &mv : moves)
        if (mv.tower && mv.layer == layer) {
            out.min_x = std::min(out.min_x, mv.x);
            out.max_x = std::max(out.max_x, mv.x);
            out.widths.insert(std::round(mv.width * 1000.) / 1000.);
        }
    return out;
}

// How far the tower reaches past the same plate's tower without a brim, per side, on a layer.
double brim_reach(const TowerLayer &with, const TowerLayer &without)
{
    return 0.5 * ((without.min_x - with.min_x) + (with.max_x - without.max_x));
}

} // namespace

// Owner hand test 2026-12-04 (H2D 0.8 + 0.2): the 0.8 laid the prime tower brim about four times the brim width, with a
// stepped chamfer some 15 mm wide, and the brim width setting changed nothing visible. The loops were counted at the 0.2's
// 0.25 mm structure width and laid at the 0.8's 1.0 mm. They are now counted at the width they are laid at (Bambu Studio
// 2.9.1 brim_chamfer_loops_num(..., line_width)).
TEST_CASE("Mixed nozzles: the prime tower brim follows its width setting at the width of the nozzle that lays it",
          "[AdaptiveLayerMerge][FirstLayer][GCode][TowerBrim]")
{
    auto slice = [](const char *brim) {
        BedSliceOptions opt;
        opt.low_overhang = true;
        opt.tower        = true;
        opt.tower_brim   = brim;
        const BedSlice s = slice_h2d_08_02(opt);
        REQUIRE(s.first_layer == Approx(0.4));
        return slab_moves(s.gcode);
    };
    const std::vector<SlabMove> none  = slice("0");
    const std::vector<SlabMove> three = slice("3");
    const std::vector<SlabMove> six   = slice("6");
    const TowerLayer base0 = tower_layer(none, 0), base1 = tower_layer(none, 1);
    const TowerLayer b3_0 = tower_layer(three, 0), b3_1 = tower_layer(three, 1);
    const TowerLayer b6_0 = tower_layer(six, 0);
    REQUIRE(base0.any());
    REQUIRE(b3_0.any());
    REQUIRE(b6_0.any());
    // The tower's first layer, brim included, is the 0.8's at its own 1.0 mm.
    CHECK(b3_0.widths == std::set<double>{ 1. });
    CHECK(b6_0.widths == std::set<double>{ 1. });
    // Loops at the 1.0 mm line spaced 1.0 - 0.4 x (1 - pi/4) = 0.914 mm: 3 mm -> 3 loops (2.74 mm), 6 mm -> 7 (6.40 mm).
    // Before: 18 and 37 loops (16 mm and 34 mm).
    const double reach3 = brim_reach(b3_0, base0), reach6 = brim_reach(b6_0, base0);
    INFO("brim reach 3 mm: " << reach3 << ", 6 mm: " << reach6);
    CHECK(reach3 > 1.5);
    CHECK(reach3 < 3. + 1.);
    CHECK(reach6 > 4.5);
    CHECK(reach6 < 6. + 1.);
    // The setting shows: 3 mm more brim reaches about 3 mm further.
    CHECK(reach6 - reach3 > 2.);
    // The chamfer above the first layer stays within its 3 mm (before: 16 loops, some 15 mm).
    if (b3_1.any() && base1.any())
        CHECK(brim_reach(b3_1, base1) < 3. + 0.5);
}

// A tower on two nozzles of one size keeps its brim: counted and laid at the structure width as before.
TEST_CASE("One nozzle size: the prime tower brim is unchanged", "[NozzleProcess][GCode][TowerBrim]")
{
    auto slice = [](const char *brim) {
        BedSliceOptions opt;
        opt.uniform_04 = true;
        opt.tower      = true;
        opt.tower_brim = brim;
        return slab_moves(slice_h2d_08_02(opt).gcode);
    };
    const std::vector<SlabMove> none  = slice("0");
    const std::vector<SlabMove> three = slice("3");
    const TowerLayer base0 = tower_layer(none, 0), b3_0 = tower_layer(three, 0);
    REQUIRE(base0.any());
    REQUIRE(b3_0.any());
    REQUIRE(b3_0.widths.size() == 1);
    // Loops of the structure width w at the first layer height h, spaced s = w - h x (1 - pi/4): int((3 + s / 2) / s) of them.
    const double w = *b3_0.widths.begin(), h = 0.2, s = w - h * (1. - PI / 4.);
    const int    loops = int((3. + s / 2.) / s);
    const double reach = brim_reach(b3_0, base0);
    INFO("width " << w << ", spacing " << s << ", loops " << loops << ", reach " << reach);
    // A rib wall's loops grow a little less than one spacing each at the rib tips.
    CHECK(reach > 0.75 * loops * s);
    CHECK(reach < loops * s + s);
}

// Owner A/B 2026-12-03: the same objects on the 0.8's filament alone print a normal first layer; mixed with the 0.2 (off the
// bed) they must too, also when the object is sunk through the bed.
TEST_CASE("A/B: the 0.8 object's layer 1 is the same with and without the 0.2 in use, sunk or not", "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    for (double sink : { 0., 0.5 }) {
        auto first_layer = [sink](bool single) {
            BedSliceOptions opt;
            opt.low_overhang    = true;
            opt.single_filament = single;
            opt.sink            = sink;
            const BedSlice slice = slice_h2d_08_02(opt);
            double area = 0.; // extruded length on layer 1 by the 0.8, object features only
            double height = 0.;
            const std::vector<SlabMove> moves = slab_moves(slice.gcode);
            for (size_t i = 1; i < moves.size(); ++ i)
                if (moves[i].layer == 0 && moves[i].tool == 0 && ! moves[i].tower && moves[i].feature.find("Support") == std::string::npos &&
                    moves[i - 1].layer == 0) {
                    area  += std::hypot(moves[i].x - moves[i - 1].x, moves[i].y - moves[i - 1].y);
                    height = moves[i].height;
                }
            for (const std::string &w : slice.warnings)
                CHECK(w.find("prints nothing on the first layer") == std::string::npos);
            return std::make_pair(area, height);
        };
        INFO("sunk " << sink);
        const auto single = first_layer(true);
        const auto mixed  = first_layer(false);
        REQUIRE(single.first > 100.);
        // Same first layer footprint; the mixed plate prints it at the 0.8's 0.4 mm, the single one at the plate's own.
        CHECK(mixed.first > 0.8 * single.first);
        CHECK(mixed.second == Approx(0.4));
    }
}

// Owner decision 2026-12-03 (rule (a), option 1): with a 0.2 part on the bed too, the 0.8 object keeps its thick first slab,
// and that slab prints as its first layer, not as an ordinary later layer: the same wall speed, line width, acceleration
// and fan as the 0.8's first layer on a plate without the 0.2 (path_touches_bed, Bambu Studio), its first layer nozzle
// temperature, a bottom surface fill and a bead for the slab's height. The 0.2's own first layer does not change.
TEST_CASE("Rule (a): the 0.8's thick first slab prints with first layer settings, the 0.2's first layer is unchanged",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    // The 0.8's first printed layer: its moves, per feature.
    auto first_moves = [](const std::string &gcode, int tool) {
        std::vector<SlabMove> out;
        int layer = -1;
        for (const SlabMove &mv : slab_moves(gcode))
            if (mv.tool == tool && ! mv.tower && ! mv.feature.empty()) {
                if (layer < 0)
                    layer = mv.layer;
                if (mv.layer == layer)
                    out.push_back(mv);
            }
        return out;
    };
    auto feed_of = [](const std::string &gcode, int tool, int layer, const std::string &feature) {
        // The F set for a feature's moves on a layer (the highest, as moves keep the last F).
        std::istringstream in(gcode);
        std::string        line, feat;
        int                l = -1, t = -1, f = 0, best = 0;
        bool               in_cfg = false;
        static const std::regex f_re(R"(\bF([0-9.]+))"), e_re(R"(\bE[0-9.])");
        while (std::getline(in, line)) {
            if (line.rfind("; CONFIG_BLOCK_START", 0) == 0) in_cfg = true;
            if (line.rfind("; CONFIG_BLOCK_END", 0) == 0) { in_cfg = false; continue; }
            if (in_cfg) continue;
            std::smatch m;
            if (line.rfind("; CHANGE_LAYER", 0) == 0) { ++ l; continue; }
            if (line.rfind("; FEATURE: ", 0) == 0) { feat = line.substr(11); continue; }
            if (line.size() > 1 && line[0] == 'T' && std::isdigit((unsigned char) line[1])) { t = std::atoi(line.c_str() + 1); feat.clear(); continue; }
            if (line.rfind("G1", 0) != 0) continue;
            if (std::regex_search(line, m, f_re)) f = int(std::stod(m[1].str()));
            if (l == layer && t == tool && feat == feature && std::regex_search(line, e_re))
                best = std::max(best, f);
        }
        return best;
    };

    BedSliceOptions mixed_opt;
    mixed_opt.fine_on_bed = true;
    const BedSlice mixed = slice_h2d_08_02(mixed_opt);
    INFO("G-code in " << dump_gcode(mixed.gcode, "mixed_rule_a_slab"));
    BedSliceOptions coarse_opt;
    coarse_opt.fine_on_bed     = true;
    coarse_opt.single_filament = true;
    const BedSlice coarse = slice_h2d_08_02(coarse_opt);
    INFO("0.8 only: " << dump_gcode(coarse.gcode, "mixed_rule_a_08_only"));
    BedSliceOptions fine_opt;
    fine_opt.fine_on_bed = true;
    fine_opt.all_fine    = true;
    const BedSlice fine_only = slice_h2d_08_02(fine_opt);
    INFO("0.2 only: " << dump_gcode(fine_only.gcode, "mixed_rule_a_02_only"));
    CHECK(mixed.first_layer == Approx(0.1));

    // The 0.8: its slab is its first printed layer, after the plate's first layer.
    const std::vector<SlabMove> slab = first_moves(mixed.gcode, 0);
    const std::vector<SlabMove> ref  = first_moves(coarse.gcode, 0);
    REQUIRE(! slab.empty());
    REQUIRE(! ref.empty());
    REQUIRE(slab.front().layer > 0);
    CHECK(ref.front().layer == 0);
    std::set<std::string> slab_features;
    for (const SlabMove &mv : slab) {
        INFO("slab move " << mv.feature << " on layer " << mv.layer);
        slab_features.insert(mv.feature);
        CHECK(mv.height == Approx(0.4));
        CHECK(mv.accel == 500);
        CHECK(mv.fan == 0);
    }
    CHECK(slab_features.count("Bottom surface") == 1);
    CHECK(slab_features.count("Internal solid infill") == 0);
    CHECK(slab_features.count("Sparse infill") == 0);
    for (const char *wall : { "Outer wall", "Inner wall" }) {
        INFO(wall);
        double slab_width = 0., ref_width = 0.;
        for (const SlabMove &mv : slab) if (mv.feature == wall) slab_width = mv.width;
        for (const SlabMove &mv : ref)  if (mv.feature == wall) ref_width  = mv.width;
        CHECK(slab_width > 0.);
        CHECK(slab_width == Approx(ref_width));
        const int slab_feed = feed_of(mixed.gcode, 0, slab.front().layer, wall);
        CHECK(slab_feed > 0);
        CHECK(slab_feed == feed_of(coarse.gcode, 0, 0, wall));
    }
    // First layer nozzle temperature (230) through the slab; the later one (220) only above it.
    CHECK(first_layer_with_temperature(mixed.gcode, 220) > slab.front().layer);

    // The 0.2: its first layer is the plate's first layer, the same as on a 0.2-only plate.
    const std::vector<SlabMove> fine     = first_moves(mixed.gcode, 1);
    const std::vector<SlabMove> fine_ref = first_moves(fine_only.gcode, 1);
    REQUIRE(! fine.empty());
    REQUIRE(! fine_ref.empty());
    CHECK(fine.front().layer == 0);
    CHECK(fine_ref.front().layer == 0);
    for (const SlabMove &mv : fine) {
        CHECK(mv.height == Approx(0.1));
        CHECK(mv.accel == 500);
    }
    for (const char *wall : { "Outer wall", "Inner wall" }) {
        INFO("0.2 " << wall);
        double w = 0., w_ref = 0.;
        for (const SlabMove &mv : fine)     if (mv.feature == wall) w     = mv.width;
        for (const SlabMove &mv : fine_ref) if (mv.feature == wall) w_ref = mv.width;
        CHECK(w > 0.);
        CHECK(w == Approx(w_ref));
        CHECK(feed_of(mixed.gcode, 1, 0, wall) == feed_of(fine_only.gcode, 1, 0, wall));
    }
}

// Owner screenshot 2026-12-03: "prints nothing on the first layer: its bed contact (about 14.39 mm wide) is too narrow for the
// first-layer wall line width (0.82 mm)". With the 0.2 on the bed the 0.8 object's first layer is empty on purpose (its slab
// prints it from layer 2 down to the bed); a 20 mm contact is not narrow, so no warning.
TEST_CASE("A bed slab under a 20 mm contact raises no narrow first layer warning", "[AdaptiveLayerMerge][FirstLayer]")
{
    BedSliceOptions opt;
    opt.fine_on_bed  = true;
    opt.low_overhang = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    for (const std::string &w : slice.warnings)
        CHECK(w.find("prints nothing on the first layer") == std::string::npos);
}

TEST_CASE("Support on Default with the 0.2 on the bed: the whole first layer is the 0.2's 0.1 mm layer, tower included",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    BedSliceOptions opt;
    opt.low_overhang = true;
    opt.tower        = true;
    opt.fine_on_bed  = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    INFO("G-code in " << dump_gcode(slice.gcode, "mixed_fine_first_layer_default_support"));
    bool   fine_on_first = false;
    bool   tower_first   = false;
    double thickest      = 0.;
    for (const SlabMove &mv : slab_moves(slice.gcode))
        if (mv.layer == 0) {
            fine_on_first |= mv.tool == 1;
            tower_first   |= mv.tower;
            thickest       = std::max(thickest, mv.height);
        }
    REQUIRE(fine_on_first);
    CHECK(tower_first);
    CHECK(thickest <= slice.first_layer + EPSILON);
}

// Owner decision 2026-12-03: support filament matching keeps its pick; a matched filament whose nozzle cannot print the
// support layers is named in a warning, with no automatic fallback.
TEST_CASE("Support filament matching on a 0.1 mm plate names the 0.8's filament it can pick", "[AdaptiveLayerMerge][Support]")
{
    BedSliceOptions opt;
    opt.low_overhang     = true;
    opt.support_matching = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    bool named_08 = false, named_02 = false;
    for (const std::string &w : slice.warnings)
        if (w.find("Support filament matching") != std::string::npos) {
            named_08 |= w.find("filament 1 for") != std::string::npos;
            named_02 |= w.find("filament 2 for") != std::string::npos;
        }
    CHECK(named_08);
    CHECK_FALSE(named_02);
}

TEST_CASE("By object: the all-slab object prints its slab and its brim", "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    BedSliceOptions opt;
    opt.separate_objects = true;
    opt.by_object        = true;
    opt.brim             = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    INFO("G-code in " << dump_gcode(slice.gcode, "mixed_bed_slab_by_object"));
    const std::vector<SlabMove> moves = slab_moves(slice.gcode);
    bool   brim_08   = false;
    int    brim_08_tool   = -1;
    double brim_08_height = 0.;
    double thinnest  = 1.;
    bool   slab_seen = false;
    for (const SlabMove &mv : moves) {
        if (mv.feature == "Brim" && mv.x < 140.) {
            brim_08        = true;
            brim_08_tool   = mv.tool;
            brim_08_height = mv.height;
        }
        if (mv.tool == 0 && ! mv.feature.empty() && mv.feature != "Brim" && ! mv.tower) {
            thinnest  = std::min(thinnest, mv.height);
            slab_seen = slab_seen || std::abs(mv.height - 0.4) < 1e-6;
        }
    }
    CHECK(brim_08);
    // By object no other filament is on the bed for the 0.8's object, so its brim goes down with its slab (it printed the
    // brim 0.25 mm wide on the plate's 0.1 mm first layer).
    CHECK_FALSE(any_has(slice.warnings, "Printing by object with a thicker first slab"));
    CHECK(brim_08_tool == 0);
    CHECK_THAT(brim_08_height, Catch::Matchers::WithinAbs(0.4, 1e-6));
    CHECK(slab_seen);
    CHECK(thinnest >= 0.16 - EPSILON);
}

TEST_CASE("The owner's plate: a 0.8 body with a 0.2 part inside it from z 5 prints a 0.4 first layer, tower on",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    BedSliceOptions opt;
    opt.owner_eye = true;
    opt.tower     = true;
    const BedSlice slice = slice_h2d_08_02(opt);
    INFO("G-code in " << dump_gcode(slice.gcode, "mixed_bed_owner_eye"));
    CHECK_THAT(slice.first_layer, Catch::Matchers::WithinAbs(0.4, 1e-6));
    CHECK(any_has(slice.warnings, "The first layer prints at 0.4 mm instead of 0.1 mm"));
    int first_02 = -1, first_tower_08 = -1;
    for (const SlabMove &mv : slab_moves(slice.gcode)) {
        if (mv.tool == 1 && ! mv.tower && ! mv.feature.empty() && first_02 < 0)
            first_02 = mv.layer;
        if (mv.tool == 0 && mv.tower && first_tower_08 < 0)
            first_tower_08 = mv.layer;
    }
    // The 0.2 part starts at z 5, the 0.8 prints the first layer and the tower's from layer 0.
    CHECK(first_02 > 0);
    CHECK(first_tower_08 == 0);
}

TEST_CASE("A one layer 0.8 part on the bed beside the 0.2 is too thin for a slab, and the slicer says so",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    // Review S5: the plate check before slicing sees a slab fit on the uniform stack; the planner finds a one layer run.
    const BedSlice slice = slice_h2d_08_02(true, 0.1);
    CHECK(any_has(slice.warnings, "prints the 0.1 mm first layer with a 0.8 mm nozzle"));
}

TEST_CASE("A 0.2 part that starts inside the 0.8's bed slab, just above the bed, is named in a warning",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    // Review S6 (lead decision): Bambu's rule stays, the slab keeps the layer-0 outline and fills over the part's lowest
    // layers; the slicer names the object and the filament.
    BedSliceOptions opt;
    opt.owner_eye = true;
    opt.eye_z     = 0.1;
    const BedSlice slice = slice_h2d_08_02(opt);
    CHECK_THAT(slice.first_layer, Catch::Matchers::WithinAbs(0.1, 1e-6));
    CHECK(any_has(slice.warnings, "Object base: filament 2 starts just above the bed, inside the first slab of a larger nozzle"));
}

// Owner hand test 2026-12-03 (plate 4): support the 0.8 prints from layer 2 up came out 0.22 mm wide, the 0.2 process's
// width, at the 0.2's line pitch. The 0.8 now prints its support at its own width (its per-nozzle process, or the plate
// width scaled from the finest nozzle, as Bambu Studio does) with the line pitch that width gives: its spacing plus the gap
// the user set. The 0.2's support and plates with one nozzle in use are unchanged.
namespace {
struct SupportLines
{
    std::map<double, int> widths;  // width -> moves
    double                pitch { 0. };   // median distance between neighbouring parallel base lines on `pitch_layer`
    int                   pitch_layer { -1 };
    double                pitch_height { 0. };
    double                majority() const {
        double best = 0.;
        int    n    = 0;
        for (const auto &[w, c] : widths)
            if (c > n) { n = c; best = w; }
        return best;
    }
};
// The tool's support moves from layer 2 up (layer 1 is the first layer, with its own width), and the line pitch on its
// support layer with the most long base lines.
SupportLines support_lines(const std::string &gcode, int tool, const std::string &feature = "Support", double min_height = 0.)
{
    SupportLines out;
    const std::vector<SlabMove> moves = slab_moves(gcode);
    std::map<int, std::vector<double>> xs, ys;   // layer -> the coordinate across long lines along Y / along X
    std::map<int, double> heights;
    // The tool's first layer on the bed (layer 1, or its bed slab) prints with first layer settings: skipped.
    int bed_layer = -1;
    for (const SlabMove &mv : moves)
        if (mv.tool == tool) { bed_layer = mv.layer; break; }
    for (size_t i = 1; i < moves.size(); ++ i) {
        const SlabMove &mv = moves[i], &prev = moves[i - 1];
        if (mv.tool != tool || mv.tower || mv.feature != feature || mv.layer <= bed_layer)
            continue;
        // Interfaces right under an object keep the layer height of what they carry; only slabs (thicker than the
        // 0.2's 0.1 mm layers) are pinned to the 0.8.
        if (min_height > 0. && mv.height < min_height)
            continue;
        ++ out.widths[std::round(mv.width * 1000.) / 1000.];
        if (prev.layer != mv.layer || prev.tool != tool || prev.tower)
            continue;
        const double dx = mv.x - prev.x, dy = mv.y - prev.y;
        if (std::abs(dy) < 0.01 && std::abs(dx) > 3.)
            ys[mv.layer].push_back(mv.y);
        else if (std::abs(dx) < 0.01 && std::abs(dy) > 3.)
            xs[mv.layer].push_back(mv.x);
        heights[mv.layer] = mv.height;
    }
    size_t most = 0;
    for (auto *across : { &xs, &ys })
        for (auto &[layer, v] : *across)
            // At least four parallel lines, so the median is a pitch and not the width of the area.
            if (v.size() > most && v.size() >= 4) {
                std::sort(v.begin(), v.end());
                std::vector<double> d;
                for (size_t k = 1; k < v.size(); ++ k)
                    if (v[k] - v[k - 1] > 0.05)
                        d.push_back(v[k] - v[k - 1]);
                if (d.empty())
                    continue;
                std::sort(d.begin(), d.end());
                most             = v.size();
                out.pitch        = d[d.size() / 2];
                out.pitch_layer  = layer;
                out.pitch_height = heights[layer];
            }
    return out;
}
} // namespace

TEST_CASE("Support the 0.8 prints from layer 2 up takes the 0.8's width and line pitch", "[AdaptiveLayerMerge][Support][GCode]")
{
    // The 0.10 mm 0.2 process: 0.22 mm support, 2.5 mm between support lines. The bundle's per-nozzle process gives the 0.8
    // 0.82 (nozzle_support_line_width 0.82,0.22); "0,0" takes it away, and the plate's 0.22 scales to 0.88 on the 0.8.
    const double gap = 2.5;
    // pitch: the support column is wide enough for parallel base lines (the owner's plate shape); a small column under
    // the 0.8 block is mostly its wall, so only its widths are checked.
    auto check = [gap](const BedSlice &slice, double width, const char *stem, bool pitch = false) {
        INFO("G-code in " << dump_gcode(slice.gcode, stem));
        const SupportLines coarse = support_lines(slice.gcode, 0);
        REQUIRE(! coarse.widths.empty());
        for (const auto &[w, n] : coarse.widths) {
            INFO(n << " 0.8 support moves at " << w);
            CHECK(w == Approx(width).margin(0.006));
        }
        if (pitch) {
            REQUIRE(coarse.pitch_layer >= 0);
            INFO("pitch " << coarse.pitch << " on layer " << coarse.pitch_layer << " at " << coarse.pitch_height);
            const double spacing = Flow(float(width), float(coarse.pitch_height), 0.8f).spacing();
            CHECK(coarse.pitch == Approx(spacing + gap).margin(0.12));
        }
        // Interface slabs the 0.8 prints take its width too.
        const SupportLines roof = support_lines(slice.gcode, 0, "Support interface", 0.15);
        for (const auto &[w, n] : roof.widths) {
            INFO(n << " 0.8 interface slab moves at " << w);
            CHECK(w == Approx(width).margin(0.006));
        }
    };
    BedSliceOptions opt;
    SECTION("support on Default, nothing of the 0.2 on the bed (the owner's plate 4)") {
        opt.low_overhang = true;
        opt.overhang_z   = 5.;
        SECTION("normal support, per-nozzle process: the 0.8's 0.82") {
            // Its base column (z 0.4 to 2) has five 0.82 lines per layer: the pitch is measured.
            check(slice_h2d_08_02(opt), 0.82, "mixed_support_default_nozzle", true);
        }
        SECTION("normal support, no per-nozzle width: the plate's 0.22 scaled to the 0.8, 0.88") {
            opt.support_widths = "0,0";
            check(slice_h2d_08_02(opt), 0.88, "mixed_support_default_scaled", true);
        }
        SECTION("tree support, default style (organic): the 0.8's 0.82") {
            opt.support_style = "default";
            check(slice_h2d_08_02(opt), 0.82, "mixed_support_default_organic");
        }
        SECTION("tree hybrid (TreeSupport.cpp): the 0.8's 0.82") {
            opt.support_style = "tree_hybrid";
            check(slice_h2d_08_02(opt), 0.82, "mixed_support_default_hybrid");
        }
        SECTION("tree hybrid (TreeSupport.cpp), no per-nozzle width: 0.88") {
            opt.support_style  = "tree_hybrid";
            opt.support_widths = "0,0";
            check(slice_h2d_08_02(opt), 0.88, "mixed_support_default_hybrid_scaled");
        }
    }
    SECTION("support on the 0.8's filament, the 0.2 on the bed") {
        opt.fine_on_bed     = true;
        opt.floating_coarse = true;
        SECTION("normal support") {
            check(slice_h2d_08_02(opt), 0.82, "mixed_support_width_nozzle");
        }
        SECTION("tree hybrid (TreeSupport.cpp)") {
            opt.support_style = "tree_hybrid";
            check(slice_h2d_08_02(opt), 0.82, "mixed_support_width_hybrid");
        }
    }
}

TEST_CASE("Support the 0.2 prints keeps the 0.2's 0.22, and so does a plate with one nozzle in use", "[AdaptiveLayerMerge][Support][GCode]")
{
    BedSliceOptions opt;
    opt.fine_on_bed      = true;
    opt.floating_coarse  = true;
    opt.support_filament = 2;
    auto check = [](const BedSlice &slice, const char *stem) {
        INFO("G-code in " << dump_gcode(slice.gcode, stem));
        const SupportLines fine = support_lines(slice.gcode, 1);
        REQUIRE(! fine.widths.empty());
        for (const auto &[w, n] : fine.widths) {
            INFO(n << " moves at " << w);
            CHECK(w == Approx(0.22).margin(0.006));
        }
        if (fine.pitch_layer >= 0) {
            INFO("pitch " << fine.pitch << " on layer " << fine.pitch_layer);
            CHECK(fine.pitch == Approx(Flow(0.22f, float(fine.pitch_height), 0.2f).spacing() + 2.5).margin(0.12));
        }
    };
    SECTION("0.8 and 0.2 in use, support on the 0.2") {
        check(slice_h2d_08_02(opt), "mixed_support_width_fine");
    }
    SECTION("0.8 and 0.2 in use, support on the 0.2, per-nozzle process") {
        opt.support_widths = "0.82,0.22";
        check(slice_h2d_08_02(opt), "mixed_support_width_fine_nozzle");
    }
    SECTION("tree support, support on the 0.2") {
        opt.support_style = "tree_hybrid";
        check(slice_h2d_08_02(opt), "mixed_support_width_fine_tree");
    }
    SECTION("only the 0.2 in use") {
        opt.all_fine = true;
        check(slice_h2d_08_02(opt), "mixed_support_width_one_nozzle");
    }
}
