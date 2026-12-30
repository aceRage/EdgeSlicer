// A nozzle rack (H2C right, H3C, P3C) can hold Standard and High Flow nozzles side by side. A filament has to print with the
// values of the nozzle it is put on, not with those of its extruder's type: a filament on a Standard place of a High Flow
// extruder went out at 40 mm3/s where 25 is allowed, and one on a High Flow place of a Standard extruder at 25.

#include <catch2/catch.hpp>

#include "libslic3r/BambuFlowSupport.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/NozzleProcess.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

const char *MIXED_RACK = "0.4:standard,0.4:standard,0.4:standard,0.4:high_flow,0.4:high_flow,0.4:high_flow";

PresetBundle &flow_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch        = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("rackflow_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    auto              library  = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, "BBL", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *bundle;
}

// `count` PLA Basic filaments on `printer` ("H2C", "H3C"), nothing slowed down for cooling.
DynamicPrintConfig plate_config(const std::string &printer, size_t count)
{
    const std::string filament = "Bambu PLA Basic @BBL " + printer;
    PresetBundle     &b        = flow_bundle();
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab " + printer + " 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL " + printer, true));
    REQUIRE(b.filaments.select_preset_by_name(filament, true));
    b.set_num_filaments(unsigned(count), std::vector<std::string>(count, "#E01919"));
    b.filament_presets     = std::vector<std::string>(count, filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({ { "gcode_comments", 0 }, { "wipe_tower_x", "165" }, { "wipe_tower_y", "220" } });
    for (unsigned char &slow : cfg.option<ConfigOptionBools>("slow_down_for_layer_cooling")->values)
        slow = 0;
    return cfg;
}

// Filament 1 on the left, 2 and 3 on the right, whose rack holds three Standard and three High Flow nozzles: filament 2 on
// place 1 (Standard), filament 3 on place 5 (High Flow).
DynamicPrintConfig h2c_config(const std::string &nozzle_types)
{
    DynamicPrintConfig cfg = plate_config("H2C", 3);
    cfg.set_deserialize_strict({ { "nozzle_volume_type", nozzle_types }, { "filament_map_mode", "Manual" }, { "filament_map", "1,2,2" } });
    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { "", MIXED_RACK };
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values        = { 0, 1, 5 };
    // As the sidebar hands it over: each filament the type of its extruder.
    const std::vector<FilamentVolumeType> types =
        BambuFlowSupport::filament_volume_types_from_map({ 1, 2, 2 }, cfg.option<ConfigOptionEnumsGeneric>("nozzle_volume_type")->values, 3);
    cfg.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values.assign(types.begin(), types.end());
    return cfg;
}

// One flat box per filament.
void add_boxes(Model &model, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        TriangleMesh box = Test::mesh(Test::TestMesh::cube_20x20x20);
        box.scale(Vec3f(2.f, 2.f, 0.1f));
        ModelObject *object = model.add_object();
        object->name        = "box" + std::to_string(i);
        object->add_volume(box);
        object->volumes.front()->name = object->name;
        object->config.set("extruder", int(i + 1));
        object->add_instance();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(70. + 80. * double(i), 110., 0.));
        object->ensure_on_bed();
    }
}

std::string slice(const DynamicPrintConfig &cfg, Print &print, const Model &model)
{
    print.is_BBL_printer() = true;
    print.apply(model, cfg);
    const StringObjectException error = print.validate();
    REQUIRE(error.string == "");
    print.set_status_silent();
    return Test::gcode(print);
}

// The highest flow (mm3/s) of each filament's infill and walls, from the moves of the G-code.
std::vector<double> peak_flows(const std::string &gcode, size_t count)
{
    std::vector<double> out(count, 0.);
    std::istringstream  ss(gcode);
    size_t              filament = 0;
    std::string         feature;
    double              x = 0., y = 0., feed = 0.;
    const auto          word = [](const std::string &line, char letter, double &value) {
        const size_t at = line.find(std::string(" ") + letter);
        if (at == std::string::npos)
            return false;
        value = std::atof(line.c_str() + at + 2);
        return true;
    };
    for (std::string line; std::getline(ss, line);) {
        if (line.size() >= 2 && line[0] == 'T' && line[1] >= '0' && line[1] <= '9') {
            if (const int tool = std::atoi(line.c_str() + 1); tool < int(count))
                filament = size_t(tool);
        } else if (line.rfind("; FEATURE: ", 0) == 0)
            feature = line.substr(11);
        else if (line.rfind("G1 ", 0) == 0 || line.rfind("G0 ", 0) == 0) {
            line = line.substr(0, line.find(';'));
            const double from_x = x, from_y = y;
            double       e      = 0.;
            word(line, 'X', x);
            word(line, 'Y', y);
            word(line, 'F', feed);
            const double length = std::hypot(x - from_x, y - from_y);
            if (word(line, 'E', e) && e > 0. && length > 1. && feed > 0. &&
                (feature.find("infill") != std::string::npos || feature.find("wall") != std::string::npos))
                out[filament] = std::max(out[filament], e * PI * 1.75 * 1.75 / 4. / (length / (feed / 60.)));
        } else if (line.rfind("G2 ", 0) == 0 || line.rfind("G3 ", 0) == 0) {
            word(line, 'X', x);
            word(line, 'Y', y);
        }
    }
    return out;
}

std::string header_value(const std::string &gcode, const std::string &key)
{
    const std::string tag = "; " + key + " = ";
    const size_t      at  = gcode.find(tag);
    if (at == std::string::npos)
        return {};
    return gcode.substr(at + tag.size(), gcode.find('\n', at) - at - tag.size());
}

// PLA Basic: 25 mm3/s on a Standard nozzle, 40 on a High Flow one.
void check_flow(double flow, bool high_flow)
{
    if (high_flow) {
        CHECK(flow > 30.);
        CHECK(flow < 41.);
    } else {
        CHECK(flow > 10.);
        CHECK(flow < 25.5);
    }
}

using Types = std::vector<int>;

} // namespace

TEST_CASE("H2C: a filament prints with the values of the rack nozzle it is on", "[RackFlowType][GCode]")
{
    Model model;
    add_boxes(model, 3);

    for (const char *sequence : { "by layer", "by object" })
        DYNAMIC_SECTION("High Flow extruder, " << sequence)
        {
            DynamicPrintConfig cfg = h2c_config("Standard,High Flow");
            cfg.set_deserialize_strict({ { "print_sequence", sequence } });
            Print                     print;
            const std::string         gcode = slice(cfg, print, model);
            const std::vector<double> flows = peak_flows(gcode, 3);
            check_flow(flows[0], false);
            check_flow(flows[1], false);
            check_flow(flows[2], true);
            CHECK(print.config().filament_volume_type.values == Types{ fvtStandard, fvtStandard, fvtHighFlow });
            // What apply() worked out for the extruder's type follows: the retraction the preset has for each nozzle type.
            CHECK_THAT(print.config().retraction_length.get_at(1), Catch::Matchers::WithinAbs(0.4, 1e-6));
            CHECK_THAT(print.config().retraction_length.get_at(2), Catch::Matchers::WithinAbs(0.8, 1e-6));
            // The maps the printer reads say what they said.
            CHECK(header_value(gcode, "filament_map") == "1,2,2");
            CHECK(header_value(gcode, "filament_volume_map") == "0,0,1");
            // The same settings again keep the slice.
            CHECK(print.apply(model, cfg) != PrintBase::APPLY_STATUS_INVALIDATED);
            CHECK(print.config().filament_volume_type.values == Types{ fvtStandard, fvtStandard, fvtHighFlow });
        }

    SECTION("Standard extruder: the filament on the High Flow place gets its values")
    {
        Print                     print;
        const std::vector<double> flows = peak_flows(slice(h2c_config("Standard,Standard"), print, model), 3);
        check_flow(flows[0], false);
        check_flow(flows[1], false);
        check_flow(flows[2], true);
        CHECK_THAT(print.config().retraction_length.get_at(2), Catch::Matchers::WithinAbs(0.8, 1e-6));
    }
    SECTION("Hybrid extruder: Standard values, as before")
    {
        DynamicPrintConfig cfg = h2c_config("Standard,Hybrid");
        cfg.option<ConfigOptionStrings>("extruder_nozzle_stats", true)->values = { "Standard#1", "Standard#3|High Flow#3" };
        Print                     print;
        const std::vector<double> flows = peak_flows(slice(cfg, print, model), 3);
        for (double flow : flows)
            check_flow(flow, false);
        CHECK(print.config().filament_volume_type.values == Types{ fvtStandard, fvtStandard, fvtStandard });
    }
    SECTION("no rack text: every nozzle has its extruder's type")
    {
        DynamicPrintConfig cfg = h2c_config("Standard,High Flow");
        cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override")->values = { "" };
        Print                     print;
        const std::vector<double> flows = peak_flows(slice(cfg, print, model), 3);
        check_flow(flows[0], false);
        check_flow(flows[1], true);
        check_flow(flows[2], true);
    }
}

TEST_CASE("H3C: a filament prints with the values of the rack nozzle it is on", "[RackFlowType][GCode][H3C]")
{
    Model model;
    add_boxes(model, 2);
    for (const char *sequence : { "by layer", "by object" })
        for (const bool high_flow_extruder : { true, false })
            DYNAMIC_SECTION((high_flow_extruder ? "High Flow" : "Standard") << " extruder, " << sequence)
            {
                DynamicPrintConfig cfg = plate_config("H3C", 2);
                cfg.set_deserialize_strict({ { "nozzle_volume_type", high_flow_extruder ? "High Flow" : "Standard" }, { "print_sequence", sequence } });
                cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values         = { MIXED_RACK };
                cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values                = { 1, 5 };
                cfg.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values             = Types(2, high_flow_extruder ? fvtHighFlow : fvtStandard);
                Print                     print;
                const std::vector<double> flows = peak_flows(slice(cfg, print, model), 2);
                check_flow(flows[0], false);
                check_flow(flows[1], true);
                CHECK(print.apply(model, cfg) != PrintBase::APPLY_STATUS_INVALIDATED);
            }
}

// Bambu's own G-codes read {filament_max_volumetric_speed[next_filament_id]} (flow calibration M983.3, the purge of the start
// G-code). The settings hold two values per filament there, so filament 2 got the High Flow value of filament 1.
TEST_CASE("The custom G-codes read each filament's value for the nozzle it is on", "[RackFlowType][GCode][H3C]")
{
    Model model;
    add_boxes(model, 2);
    const auto probe = [&model](const std::string &nozzle_type, const std::string &rack, const std::vector<int> &slots) {
        DynamicPrintConfig cfg = plate_config("H3C", 2);
        cfg.set_deserialize_strict({ { "nozzle_volume_type", nozzle_type } });
        cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { rack };
        cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values        = slots;
        const std::vector<FilamentVolumeType> types = BambuFlowSupport::filament_volume_types_before_grouping(cfg, 2);
        cfg.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values.assign(types.begin(), types.end());
        cfg.option<ConfigOptionString>("machine_start_gcode")->value +=
            "\n;PROBE {filament_max_volumetric_speed[0]} {filament_max_volumetric_speed[1]} {filament_flow_ratio[0]} {filament_flow_ratio[1]}\n";
        // Different in each column of each filament: Standard, High Flow, Standard, High Flow.
        cfg.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values = { 11, 12, 13, 14 };
        cfg.option<ConfigOptionFloats>("filament_flow_ratio")->values           = { 0.91, 0.92, 0.93, 0.94 };
        Print             print;
        const std::string gcode = slice(cfg, print, model);
        // The settings block keeps both columns.
        CHECK(header_value(gcode, "filament_max_volumetric_speed") == "11,12,13,14");
        const size_t at = gcode.find("\n;PROBE ");
        REQUIRE(at != std::string::npos);
        return gcode.substr(at + 8, gcode.find('\n', at + 1) - at - 8);
    };
    CHECK(probe("Standard", MIXED_RACK, { 1, 5 }) == "11 14 0.91 0.94");
    CHECK(probe("Standard", MIXED_RACK, { 5, 1 }) == "12 13 0.92 0.93");
    CHECK(probe("Standard", "", { 0, 0 }) == "11 13 0.91 0.93");
    CHECK(probe("High Flow", "", { 0, 0 }) == "12 14 0.92 0.94");
}

TEST_CASE("The flow type shown before slicing is the one of the rack slot a filament is set to", "[RackFlowType]")
{
    using V = std::vector<FilamentVolumeType>;
    const auto before = [](const DynamicPrintConfig &cfg) { return BambuFlowSupport::filament_volume_types_before_grouping(cfg, 3); };

    DynamicPrintConfig cfg = h2c_config("Standard,High Flow");
    CHECK(before(cfg) == V{ fvtStandard, fvtStandard, fvtHighFlow });
    CHECK(before(h2c_config("Standard,Standard")) == V{ fvtStandard, fvtStandard, fvtHighFlow });
    CHECK(before(h2c_config("Standard,Hybrid")) == V{ fvtStandard, fvtStandard, fvtStandard });

    // No slot set and both types in the rack: the first nozzle, or the first of the type a manual map names.
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values = { 0 };
    CHECK(before(cfg) == V{ fvtStandard, fvtStandard, fvtStandard });
    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override")->values = { "", "0.4:high_flow,0.4:standard" };
    CHECK(before(cfg) == V{ fvtStandard, fvtHighFlow, fvtHighFlow });
    cfg.option<ConfigOptionInts>("filament_volume_map", true)->values = { int(nvtStandard), int(nvtStandard), int(nvtHybrid) };
    CHECK(before(cfg) == V{ fvtStandard, fvtStandard, fvtHighFlow });
    // A rack of one type.
    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override")->values = { "", "0.4:high_flow,0.4:high_flow" };
    CHECK(before(cfg) == V{ fvtStandard, fvtHighFlow, fvtHighFlow });
    // No rack text: the extruder's type.
    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override")->values = { "" };
    CHECK(before(cfg) == V{ fvtStandard, fvtHighFlow, fvtHighFlow });
}

// The calibrations write their values for the type named before the slice, so one filament has to slice exactly that one.
TEST_CASE("One filament without a rack slot slices the flow type named before the slice", "[RackFlowType][GCode][H3C]")
{
    Model model;
    add_boxes(model, 1);
    for (const char *map_mode : { "Auto For Flush", "Manual" })
        for (const char *nozzle_type : { "Standard", "High Flow" })
            for (const char *rack : { "0.4:standard,0.4:high_flow", "0.4:high_flow,0.4:standard", "0.4:high_flow,0.4:high_flow", "" })
                DYNAMIC_SECTION(nozzle_type << " extruder, rack '" << rack << "', " << map_mode)
                {
                    DynamicPrintConfig cfg = plate_config("H3C", 1);
                    cfg.set_deserialize_strict({ { "nozzle_volume_type", nozzle_type }, { "filament_map", "1" }, { "filament_map_mode", map_mode } });
                    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { rack };
                    const FilamentVolumeType type = BambuFlowSupport::filament_volume_types_before_grouping(cfg, 1).front();
                    cfg.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values = { int(type) };
                    Print print;
                    check_flow(peak_flows(slice(cfg, print, model), 1).front(), type == fvtHighFlow);
                    CHECK(print.config().filament_volume_type.values == Types{ int(type) });
                }
}

// A rack size with a process of its own has its speeds in slots added after its extruder's; each filament names its slot.
TEST_CASE("The slots of a rack nozzle's own process follow the filaments' flow types", "[RackFlowType]")
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_filaments(3);
    const std::string standard = "Direct Drive Standard", high_flow = "Direct Drive High Flow";
    // Extruder 1; extruder 2 and the two processes of its rack.
    cfg.set_key_value("print_extruder_id", new ConfigOptionInts{ 1, 1, 2, 2, 2, 2, 2, 2 });
    cfg.set_key_value("print_extruder_variant",
                      new ConfigOptionStrings{ standard, high_flow, standard, high_flow, standard, high_flow, standard, high_flow });
    cfg.set_key_value("nozzle_filament_process_slot", new ConfigOptionInts{ -1, 5, 6 });
    auto &types = cfg.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values;
    auto &slots = cfg.option<ConfigOptionInts>("nozzle_filament_process_slot")->values;

    types = { fvtHighFlow, fvtHighFlow, fvtStandard };
    CHECK_FALSE(follow_filament_flow_in_process_slots(cfg)); // right as they are
    types = { fvtHighFlow, fvtStandard, fvtHighFlow };
    CHECK(follow_filament_flow_in_process_slots(cfg));
    CHECK(slots == Types{ -1, 4, 7 }); // each in its own process
    CHECK_FALSE(follow_filament_flow_in_process_slots(cfg));
}
