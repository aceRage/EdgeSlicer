#include "MaxFlowTest.hpp"

#include "BoundingBox.hpp"
#include "Flow.hpp"
#include "PresetFlowVariant.hpp"
#include "Utils.hpp"
#include "calib.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <sstream>

namespace Slic3r {

namespace {

double front_of(const ConfigBase &config, const char *key)
{
    const auto *opt = config.option<ConfigOptionFloats>(key);
    return opt != nullptr && !opt->values.empty() ? opt->values.front() : 0.;
}

// The smaller of the values that are set.
double smaller_set(double a, double b) { return !(a > 0.) ? b : !(b > 0.) ? a : std::min(a, b); }

} // namespace

double MaxFlowTest::speed_at(double z) const
{
    return mm3_per_mm > 0. ? std::round(start / mm3_per_mm + z * (step / mm3_per_mm)) : 0.;
}

double max_flow_test_default_layer_height(double nozzle_diameter) { return nozzle_diameter * 0.8; }
double max_flow_test_line_width(double nozzle_diameter) { return nozzle_diameter * 1.75; }

double process_outer_wall_line_width(const ConfigBase &process, double nozzle_diameter)
{
    for (const char *key : { "outer_wall_line_width", "line_width" })
        if (process.option(key) != nullptr)
            if (const double width = process.get_abs_value(key, nozzle_diameter); width > 0.)
                return width;
    return Flow::auto_extrusion_width(frExternalPerimeter, float(nozzle_diameter));
}

double max_flow_test_min_layer_height(const ConfigBase &printer, double nozzle_diameter)
{
    const double smallest = front_of(printer, "min_layer_height");
    // A printer that names none: 0.04 mm for a 0.4 nozzle.
    return std::min(smallest > 0. ? smallest : 0.1 * nozzle_diameter, max_flow_test_default_layer_height(nozzle_diameter));
}

MaxFlowTestLimits max_flow_test_limits(const ConfigBase &printer, const ConfigBase &process, const ConfigBase &filament, FilamentVolumeType type)
{
    MaxFlowTestLimits limits;
    limits.speed          = smaller_set(front_of(printer, "machine_max_speed_x"), front_of(printer, "machine_max_speed_y"));
    limits.extruder_speed = front_of(printer, "machine_max_speed_e");
    double wall           = 0.;
    for (const char *key : { "outer_wall_acceleration", "default_acceleration" })
        if (const auto *opt = process.option<ConfigOptionFloats>(key); !(wall > 0.) && opt != nullptr && !opt->values.empty())
            wall = get_preset_value_at(process, *opt, ConfigFlowDomain::Process, type);
    // A process default of 0 leaves the acceleration to the printer: then the outer wall's own is not written either.
    if (const auto *opt = process.option<ConfigOptionFloats>("default_acceleration"); opt != nullptr && !opt->values.empty() &&
        !(get_preset_value_at(process, *opt, ConfigFlowDomain::Process, type) > 0.))
        wall = 0.;
    limits.acceleration = wall;
    for (const char *key : { "machine_max_acceleration_extruding", "machine_max_acceleration_x", "machine_max_acceleration_y" })
        limits.acceleration = smaller_set(limits.acceleration, front_of(printer, key));
    const double diameter = front_of(filament, "filament_diameter");
    limits.filament_area  = 0.25 * M_PI * (diameter > 0. ? diameter * diameter : 1.75 * 1.75);
    return limits;
}

double max_flow_test_speed(const MaxFlowTestLimits &limits, double straight_length, double mm3_per_mm)
{
    double speed = limits.speed;
    if (limits.acceleration > 0. && straight_length > 0.)
        // From and back to a standstill in a quarter of the straight each: half of it is left at full speed to judge.
        speed = smaller_set(speed, std::sqrt(2. * limits.acceleration * 0.25 * straight_length));
    if (limits.extruder_speed > 0. && limits.filament_area > 0. && mm3_per_mm > 0.)
        speed = smaller_set(speed, limits.extruder_speed * limits.filament_area / mm3_per_mm);
    return speed;
}

MaxFlowTest plan_max_flow_test(const ConfigBase &printer, const ConfigBase &process, const ConfigBase &filament, FilamentVolumeType type,
                               double start, double end, double step, double layer_height)
{
    MaxFlowTest  test;
    const double nozzle  = front_of(printer, "nozzle_diameter");
    test.nozzle_diameter = nozzle > 0. ? nozzle : 0.4;
    test.layer_height    = max_flow_test_default_layer_height(test.nozzle_diameter);
    // Typed as "0.32", the default stays the exact default.
    if (layer_height > 0. && std::abs(layer_height - test.layer_height) > 1e-6)
        test.layer_height = layer_height;
    test.line_width = max_flow_test_line_width(test.nozzle_diameter);
    test.start      = start;
    test.end        = end;
    test.step       = step;
    test.mm3_per_mm = Flow(float(test.line_width), float(test.layer_height), float(test.nozzle_diameter)).mm3_per_mm() *
                      calib_filament_flow_values(filament, type).flow_ratio;
    // GCode::_extrude multiplies every flow by it. 1 in nearly every process.
    if (const auto *ratio = process.option<ConfigOptionFloat>("print_flow_ratio"); ratio != nullptr && ratio->value > 0.)
        test.mm3_per_mm *= ratio->value;
    test.height    = std::min((end - start + 1) / step, MAX_FLOW_TEST_MODEL_HEIGHT);
    // On a small bed the model is narrowed to the bed less 10 mm (Plater::calib_max_vol_speed), and the straights with it.
    double straight = MAX_FLOW_TEST_STRAIGHT;
    if (const auto *area = printer.option<ConfigOptionPoints>("printable_area"); area != nullptr && area->values.size() >= 3)
        straight *= std::clamp((BoundingBoxf(area->values).size().x() - 10.) / MAX_FLOW_TEST_MODEL_WIDTH, 0.1, 1.);
    test.reachable = max_flow_test_speed(max_flow_test_limits(printer, process, filament, type), straight, test.mm3_per_mm) * test.mm3_per_mm;
    if (test.reachable > 0. && start + test.height * step > test.reachable) {
        test.height = std::max(0., (test.reachable - start) / step);
        // The last millimetre above `end` is only a margin: losing part of it is no cap.
        test.capped = test.reachable < end;
    }
    return test;
}

void apply_max_flow_test_config(const MaxFlowTest &test, DynamicPrintConfig &process, DynamicPrintConfig &filament, DynamicPrintConfig &printer,
                                DynamicPrintConfig &object, FilamentVolumeType type)
{
    if (auto *max_lh = printer.option<ConfigOptionFloats>("max_layer_height"); max_lh != nullptr && !max_lh->values.empty() &&
        max_lh->values[0] < test.layer_height)
        max_lh->values[0] = test.layer_height;

    // Orca #13658: never lower the filament's own limit.
    const double max_flow = calib_filament_flow_values(filament, type).max_volumetric_speed;
    filament.set_key_value("filament_max_volumetric_speed", new ConfigOptionFloats { std::max(max_flow, 200.0) });
    calib_lift_filament_speed_limits(filament);
    calib_lift_filament_flow_limits(filament);
    filament.set_key_value("slow_down_layer_time", new ConfigOptionFloats{0.0});
    printer.set_key_value("resonance_avoidance", new ConfigOptionBool{false});
    object.set_key_value("enable_overhang_speed", new ConfigOptionBools { false });
    object.set_key_value("enable_height_slowdown", new ConfigOptionBools { false }); // as Bambu Studio 02.09.01.70 calibrations
    object.set_key_value("wall_loops", new ConfigOptionInt(1));
    object.set_key_value("alternate_extra_wall", new ConfigOptionBool(false));
    object.set_key_value("top_shell_layers", new ConfigOptionInt(0));
    object.set_key_value("bottom_shell_layers", new ConfigOptionInt(0));
    object.set_key_value("sparse_infill_density", new ConfigOptionPercent(0));
    object.set_key_value("overhang_reverse", new ConfigOptionBool(false));
    object.set_key_value("outer_wall_line_width", new ConfigOptionFloatOrPercent(test.line_width, false));
    object.set_key_value("layer_height", new ConfigOptionFloat(test.layer_height));
    object.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btOuterAndInner));
    object.set_key_value("brim_width", new ConfigOptionFloat(5.0));
    object.set_key_value("brim_object_gap", new ConfigOptionFloat(0.0));
    process.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlTraditional));
    process.set_key_value("spiral_mode", new ConfigOptionBool(true));
    apply_max_vol_speed_spiral_starting_flow(process);
    process.set_key_value("max_volumetric_extrusion_rate_slope", new ConfigOptionFloats { 0 });
}

MaxFlowResult max_flow_result(const MaxFlowTest &test, double failure_height, bool good_to_top, double margin_percent)
{
    MaxFlowResult result;
    if (!test.valid())
        return result;
    if (good_to_top) {
        result.at_least    = true;
        result.failed_flow = test.top_flow();
        result.saved_flow  = result.failed_flow;
    } else {
        // Half a millimetre over the top is a ruler, not another tower.
        if (!(failure_height > 0.) || failure_height > test.height + 0.5 || !(margin_percent >= 0.) || margin_percent >= 100.)
            return result;
        result.failed_flow = test.flow_at(std::min(failure_height, test.height));
        result.saved_flow  = result.failed_flow * (1. - 0.01 * margin_percent);
    }
    // One decimal, never up.
    result.saved_flow = std::floor(result.saved_flow * 10. + 1e-6) / 10.;
    result.valid      = result.saved_flow > 0.;
    return result;
}

double filament_max_flow(const ConfigBase &filament, FilamentVolumeType type)
{
    return calib_filament_flow_values(filament, type).max_volumetric_speed;
}

double filament_flow_row(const ConfigBase &filament, FilamentVolumeType type, double layer_height)
{
    const auto  *tables = filament.option<ConfigOptionStrings>("filament_adaptive_flow_table");
    const auto  *modes  = filament.option<ConfigOptionStrings>("filament_flow_support");
    const size_t idx    = get_preset_flow_variant_idx(filament, ConfigFlowDomain::Filament, type);
    if (tables == nullptr || idx >= tables->values.size() ||
        // Standard's rows are not a High Flow nozzle's.
        (type == fvtHighFlow && (modes == nullptr || std::find(modes->values.begin(), modes->values.end(), FLOW_MODE_HIGH_FLOW) == modes->values.end())))
        return 0.;
    const AdaptiveFlowTable table = AdaptiveFlowTable::parse(tables->values[idx]);
    const int               row   = table.find(layer_height);
    return row >= 0 ? table.rows[size_t(row)].max_flow : 0.;
}

bool save_filament_flow_row(DynamicPrintConfig &filament, FilamentVolumeType type, double layer_height, double flow, bool set_max,
                            double nozzle_diameter, double line_width)
{
    if (AdaptiveFlowTable check; !check.set_row(layer_height, flow))
        return false;
    auto *modes = filament.option<ConfigOptionStrings>("filament_flow_support", true);
    if (modes->values.empty())
        modes->values = { FLOW_MODE_STANDARD };
    if (type == fvtHighFlow && std::find(modes->values.begin(), modes->values.end(), FLOW_MODE_HIGH_FLOW) == modes->values.end())
        modes->values.emplace_back(FLOW_MODE_HIGH_FLOW);
    const size_t idx = get_preset_flow_variant_idx(filament, ConfigFlowDomain::Filament, type);

    auto       *tables   = filament.option<ConfigOptionStrings>("filament_adaptive_flow_table", true);
    const auto *adaptive = filament.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed");
    const auto *formulas = filament.option<ConfigOptionStrings>("volumetric_speed_coefficients");
    const bool  on       = adaptive != nullptr && idx < adaptive->values.size() && adaptive->values[idx] == 1;
    if (tables->values.size() <= idx)
        tables->values.resize(idx + 1);
    if (AdaptiveFlowTable::parse(tables->values[idx]).empty()) {
        const std::string formula = on && formulas != nullptr && idx < formulas->values.size() ? formulas->values[idx] : std::string();
        tables->values[idx]       = parse_volumetric_speed_coefficients(formula).valid ?
                                        default_adaptive_flow_rows(formula, 0., layer_height, line_width, nozzle_diameter).serialize() :
                                        std::string();
    }
    if (!set_adaptive_flow_row(filament, idx, layer_height, flow))
        return false;
    if (set_max) {
        auto        *max_flow = filament.option<ConfigOptionFloats>("filament_max_volumetric_speed", true);
        const double other    = max_flow->values.empty() ? flow : max_flow->values.front();
        if (max_flow->values.size() < std::max(idx + 1, modes->values.size()))
            max_flow->values.resize(std::max(idx + 1, modes->values.size()), other);
        max_flow->values[idx] = flow;
    }
    return true;
}

// ---- records ------------------------------------------------------------------------------------------------------------

std::string max_flow_test_records_file() { return (boost::filesystem::path(data_dir()) / "max_flow_tests.json").string(); }

std::vector<MaxFlowTestRecord> parse_max_flow_test_records(const std::string &text)
{
    std::vector<MaxFlowTestRecord> records;
    const nlohmann::json           root = nlohmann::json::parse(text, nullptr, false);
    if (!root.is_object() || !root.contains("tests") || !root["tests"].is_array())
        return records;
    for (const nlohmann::json &j : root["tests"]) {
        MaxFlowTestRecord r;
        try {
            r.time                 = j.at("time").get<std::int64_t>();
            r.filament_preset      = j.at("filament").get<std::string>();
            r.printer_preset       = j.value("printer", std::string());
            r.flow_type            = j.value("flow_type", std::string(FLOW_MODE_STANDARD)) == FLOW_MODE_HIGH_FLOW ? fvtHighFlow : fvtStandard;
            r.test.nozzle_diameter = j.at("nozzle").get<double>();
            r.test.layer_height    = j.at("layer_height").get<double>();
            r.test.line_width      = j.at("line_width").get<double>();
            r.test.mm3_per_mm      = j.at("mm3_per_mm").get<double>();
            r.test.start           = j.at("start").get<double>();
            r.test.end             = j.at("end").get<double>();
            r.test.step            = j.at("step").get<double>();
            r.test.height          = j.at("height").get<double>();
            r.test.reachable       = j.value("reachable", 0.);
            r.test.capped          = j.value("capped", false);
        } catch (const std::exception &) {
            continue;
        }
        if (r.test.valid() && r.test.layer_height > 0. && !r.filament_preset.empty())
            records.push_back(std::move(r));
    }
    return records;
}

std::string serialize_max_flow_test_records(const std::vector<MaxFlowTestRecord> &records)
{
    nlohmann::json tests = nlohmann::json::array();
    for (const MaxFlowTestRecord &r : records)
        tests.push_back({ { "time", r.time }, { "filament", r.filament_preset }, { "printer", r.printer_preset },
                          { "flow_type", r.flow_type == fvtHighFlow ? FLOW_MODE_HIGH_FLOW : FLOW_MODE_STANDARD },
                          { "nozzle", r.test.nozzle_diameter }, { "layer_height", r.test.layer_height }, { "line_width", r.test.line_width },
                          { "mm3_per_mm", r.test.mm3_per_mm }, { "start", r.test.start }, { "end", r.test.end }, { "step", r.test.step },
                          { "height", r.test.height }, { "reachable", r.test.reachable }, { "capped", r.test.capped } });
    return nlohmann::json({ { "version", 1 }, { "tests", tests } }).dump(1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::vector<MaxFlowTestRecord> load_max_flow_test_records(const std::string &file)
{
    boost::nowide::ifstream in(file);
    std::stringstream       text;
    if (!in)
        return {};
    text << in.rdbuf();
    return parse_max_flow_test_records(text.str());
}

bool add_max_flow_test_record(const std::string &file, const MaxFlowTestRecord &record)
{
    std::vector<MaxFlowTestRecord> records = load_max_flow_test_records(file);
    records.insert(records.begin(), record);
    if (records.size() > MAX_FLOW_TEST_RECORDS)
        records.resize(MAX_FLOW_TEST_RECORDS);
    const std::string temp = file + ".tmp";
    {
        boost::nowide::ofstream out(temp, std::ios::trunc);
        out << serialize_max_flow_test_records(records);
        out.close();
        if (!out) {
            BOOST_LOG_TRIVIAL(error) << "Max flowrate test: the list of tests could not be written";
            return false;
        }
    }
    return !rename_file(temp, file);
}

} // namespace Slic3r
