#ifndef slic3r_test_filament_speed_helpers_hpp_
#define slic3r_test_filament_speed_helpers_hpp_

// Shared by the filament speed limit and adaptive flow table tests: how fast each filament prints each feature.

#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <utility>

namespace Slic3r { namespace Test {

struct PrintedMove
{
    std::string role;
    int         tool   = 0;
    double      speed  = 0.; // mm/s
    double      flow   = 0.; // mm3/s
    double      height = 0.; // the ;HEIGHT: tag in force, mm
    double      length = 0.; // mm
    double      z      = 0.;
};

// Every extruding XY move of the features (custom G-code and wipes excluded).
template<class Fn> void for_each_printed_move(const std::string &gcode, const DynamicPrintConfig &config, Fn fn)
{
    int         tool = 0;
    std::string role;
    double      height = 0.;
    GCodeReader reader;
    reader.apply_config(config);
    reader.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string &raw = line.raw();
        if (raw.rfind(";TYPE:", 0) == 0)
            role = raw.substr(6);
        else if (raw.rfind(";HEIGHT:", 0) == 0)
            height = std::atof(raw.c_str() + 8);
        const std::string cmd(line.cmd());
        if (cmd.size() == 2 && cmd[0] == 'T' && cmd[1] >= '0' && cmd[1] <= '9')
            tool = cmd[1] - '0';
        if ((cmd != "G1" && cmd != "G2" && cmd != "G3") || !line.has_e() || line.e() <= 0.f || role.empty() || role == "Custom")
            return;
        const double length = line.dist_XY(self); // the chord of an arc: only its speed is exact
        if (length < 0.01)
            return;
        PrintedMove move;
        move.role   = role;
        move.tool   = tool;
        move.speed  = (line.has_f() ? line.f() : self.f()) / 60.;
        move.flow   = line.e() * M_PI / 4. * 1.75 * 1.75 / length * move.speed;
        move.height = height;
        move.length = length;
        move.z      = self.z();
        fn(move);
    });
}

// The highest speed (mm/s) of each (tool, role).
inline std::map<std::pair<int, std::string>, double> peak_speeds(const std::string &gcode, const DynamicPrintConfig &config)
{
    std::map<std::pair<int, std::string>, double> out;
    for_each_printed_move(gcode, config, [&out](const PrintedMove &move) {
        double &peak = out[{ move.tool, move.role }];
        peak         = std::max(peak, move.speed);
    });
    return out;
}

inline double peak_speed(const std::string &gcode, const DynamicPrintConfig &config, int tool = -1, const std::string &role = {})
{
    double peak = 0.;
    for (const auto &[key, speed] : peak_speeds(gcode, config))
        if ((tool < 0 || key.first == tool) && (role.empty() ? key.second != "Prime tower" : key.second == role))
            peak = std::max(peak, speed);
    return peak;
}

// A vendor's shipped presets, loaded once.
inline PresetBundle &vendor_bundle(const std::string &vendor)
{
    static std::map<std::string, std::unique_ptr<PresetBundle>> bundles;
    std::unique_ptr<PresetBundle>                              &bundle = bundles[vendor];
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("fspeed_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    auto              library  = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *bundle;
}

// The U1 0.4 with its shipped TPU and the process of the given layer height ("0.08", "0.12", "0.20"). The TPU gets a High
// Flow column (the shipped one has Standard only) with twice the flow limit, and prints with the asked-for flow type.
inline DynamicPrintConfig u1_tpu_config(const std::string &layer_height, bool high_flow)
{
    PresetBundle &bundle = vendor_bundle("Snapmaker");
    bundle.printers.select_preset_by_name("Snapmaker U1 (0.4 nozzle)", true);
    bundle.prints.select_preset_by_name(layer_height + "mm Standard @Snapmaker U1 (0.4 nozzle)", true);
    bundle.filaments.select_preset_by_name("Generic TPU @U1 0.4 nozzle", true);
    bundle.filament_presets = { "Generic TPU @U1 0.4 nozzle" };
    DynamicPrintConfig config = bundle.full_config_secure();
    const double       flow   = config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->get_at(0);
    config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values = { flow, 2. * flow };
    config.option<ConfigOptionStrings>("filament_flow_support", true)->values  = { FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW };
    config.option<ConfigOptionInts>("filament_flow_step_size", true)->values   = { 2 };
    config.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values = { int(high_flow ? fvtHighFlow : fvtStandard) };
    config.set_deserialize_strict({ { "machine_start_gcode", "" }, { "machine_end_gcode", "" }, { "enable_arc_fitting", "0" },
                                    { "enable_prime_tower", "0" }, { "skirt_loops", "0" }, { "brim_type", "no_brim" },
                                    { "slow_down_for_layer_cooling", "0" }, { "enable_support", "0" } });
    return config;
}

}} // namespace Slic3r::Test

#endif
