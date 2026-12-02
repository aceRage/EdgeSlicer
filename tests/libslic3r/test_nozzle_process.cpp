// Per-nozzle process P1 (tests/design_per_nozzle_process.md, owner decisions 2026-10-29): the
// per-extruder process slot resolver, the per-nozzle process fill, the PresetBundle selection on real
// U1 / H2D profiles, and the project round trip.

#include <catch2/catch.hpp>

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
    // Both 0.2: one size, the printer preset's list as well (the project's sizes are not mixed).
    h2d_bundle({ 0.2, 0.2 });
    CHECK(b.plate_process_nozzle() == 0.);
    h2d_bundle({ 0. });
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

// H2D 0.8 (filament 1, left map slot 1) + 0.2 (filament 2) at the 0.2's 0.10 process. A 20 mm block on filament 1; on top of
// it, or beside it on the bed, a 10 mm block on filament 2.
BedSlice slice_h2d_08_02(bool fine_on_bed, double base_height = 2.)
{
    PresetBundle &b = vendor_bundle("BBL");
    b.end_nozzle_tool_view();
    prepare_h2d(b);
    b.set_nozzle_diameter_override({ 0.8, 0.2 });
    REQUIRE(b.prints.select_preset_by_name("0.10mm Standard @BBL H2D 0.2 nozzle", true));
    DynamicPrintConfig cfg = b.full_config();
    cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "1,2" }, { "enable_prime_tower", "0" },
                                 { "enable_arc_fitting", "0" }, { "slow_down_for_layer_cooling", "0,0" } });
    // A first layer bed temperature that differs from the later one, so the switch shows in the G-code.
    for (const char *plate : { "hot_plate_temp", "textured_plate_temp", "cool_plate_temp", "eng_plate_temp", "supertack_plate_temp" }) {
        if (auto *later = cfg.option<ConfigOptionInts>(plate))
            later->values.assign(later->values.size(), 55);
        if (auto *first = cfg.option<ConfigOptionInts>(std::string(plate) + "_initial_layer"))
            first->values.assign(first->values.size(), 65);
    }
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "base";
    TriangleMesh big    = Test::mesh(Test::TestMesh::cube_20x20x20);
    big.scale(Vec3f(1.f, 1.f, float(base_height / 20.)));
    object->add_volume(big)->config.set("extruder", 1);
    TriangleMesh small = Test::mesh(Test::TestMesh::cube_20x20x20);
    small.scale(Vec3f(0.5f, 0.5f, 0.1f));
    ModelVolume *top = object->add_volume(small);
    top->config.set("extruder", 2);
    // On top of the 2 mm block, or beside it from the bed up. add_volume() centres a mesh and keeps its place through the
    // volume offset, so the heights are read from the placed volumes.
    const ModelVolume *base = object->volumes.front();
    const double base_min = base->mesh().bounding_box().min.z() + base->get_offset().z();
    const double base_max = base->mesh().bounding_box().max.z() + base->get_offset().z();
    const double top_min  = top->mesh().bounding_box().min.z();
    top->set_offset(fine_on_bed ? Vec3d(30., 0., base_min - top_min) : Vec3d(5., 5., base_max - top_min));
    object->config.set("extruder", 1);
    object->add_instance();
    object->center_around_origin(false);
    object->instances.front()->set_offset(Vec3d(150., 150., 0.));
    object->ensure_on_bed();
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
    b.set_nozzle_diameter_override({ 0. });
    return out;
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
    CHECK(slice.first_layer == Approx(0.4));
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
        const boost::filesystem::path dump = boost::filesystem::temp_directory_path() / "mixed_bed_first_layer.gcode";
        { boost::nowide::ofstream os(dump.string()); os << slice.gcode; }
        for (const ToolMove &mv : moves.at(0))
            if (mv.height < 0.16 - EPSILON) {
                INFO("0.8 at height " << mv.height << " on layer " << mv.layer << "; G-code in " << dump.string());
                CHECK(mv.height >= 0.16 - EPSILON);
                break;
            }
    }
    // Layer 0 is the 0.8's and runs at the (slower) first layer speeds.
    CHECK(moves.at(0).front().layer == 0);
    CHECK(moves.at(0).front().height == Approx(0.4));
    CHECK(first_feed_max < later_feed_max);
    // The 0.2 starts above the first layer.
    CHECK(moves.at(1).front().layer > 0);
}

TEST_CASE("Both nozzles on the bed: the 0.8 prints a first slab with the first layer settings, the 0.2 its first layer",
          "[AdaptiveLayerMerge][FirstLayer][GCode]")
{
    const BedSlice slice = slice_h2d_08_02(true);
    const boost::filesystem::path dump = boost::filesystem::temp_directory_path() / "mixed_bed_slab.gcode";
    { boost::nowide::ofstream os(dump.string()); os << slice.gcode; }
    INFO("G-code in " << dump.string());
    // The plate's first layer stays the 0.2's, and no warning: the slab covers the 0.8.
    CHECK(slice.first_layer == Approx(0.1));
    CHECK_FALSE(any_has(slice.warnings, "first layer with a 0.8 mm nozzle"));
    CHECK_FALSE(any_has(slice.warnings, "The first layer prints at"));
    const auto moves = moves_per_tool(slice.gcode);
    REQUIRE(moves.count(0));
    REQUIRE(moves.count(1));
    // The 0.2 prints layer 0 at 0.1.
    CHECK(moves.at(1).front().layer == 0);
    CHECK(moves.at(1).front().height == Approx(0.1));
    // The 0.8 first extrudes the slab: 0.4 mm (4 x 0.1, half its diameter) on layer 3, nothing thinner anywhere.
    const ToolMove &slab = moves.at(0).front();
    CHECK(slab.layer == 3);
    CHECK(slab.height == Approx(0.4));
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
    CHECK(slice.first_layer == Approx(0.1));
    const auto moves = moves_per_tool(slice.gcode);
    REQUIRE(moves.count(0));
    for (const ToolMove &mv : moves.at(0)) {
        CHECK(mv.layer == 1);
        CHECK(mv.height == Approx(0.2));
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
    CHECK(bands[0].merged_height == Approx(0.4));
    CHECK(bands[1].bottom_idx == 4);
    // Without a slab the ladder starts on layer 1 as before.
    CHECK(build_adaptive_layer_ladder(at_01, 4, adaptive_layer_height_range(0.8)).front().bottom_idx == 1);
}
