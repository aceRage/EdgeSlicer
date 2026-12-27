// EDGE: the settings "Minimum layer time (pause)" and "Pause position" were removed (consistent layer time's wait replaced
// them). Projects, presets and config files that carry their keys load without an error, the values are ignored, and only
// a pause above 0 is remembered, for the notice when a project is opened.
#include <catch2/catch.hpp>

#include <algorithm>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <boost/filesystem.hpp>

#include "libslic3r/Config.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Semver.hpp"

#include <edge_test_scratch.hpp>

using namespace Slic3r;

namespace {

const std::vector<std::string> REMOVED = { "min_layer_time_pause", "min_layer_time_pause_park", "min_layer_time_pause_park_x",
                                           "min_layer_time_pause_park_y" };

template<class Config> void check_gone(const Config &config)
{
    for (const std::string &key : REMOVED) {
        CAPTURE(key);
        CHECK_FALSE(config.has(key));
    }
}

void write_file(const std::string &path, const std::string &content)
{
    std::ofstream out(path, std::ios::binary);
    out << content;
}

std::string scratch_file(const char *name)
{
    const boost::filesystem::path root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(root);
    set_temporary_dir(root.string());
    return (root / name).string();
}

} // namespace

TEST_CASE("The minimum layer time pause is no setting any more", "[Config][RemovedPause]")
{
    check_gone(DynamicPrintConfig::full_print_config());
    const std::vector<std::string> &options = Preset::print_options();
    for (const std::string &key : REMOVED) {
        CAPTURE(key);
        CHECK_FALSE(print_config_def.has(key));
        CHECK(std::find(options.begin(), options.end(), key) == options.end());
    }
}

TEST_CASE("Old minimum layer time pause keys are ignored", "[Config][RemovedPause]")
{
    const auto load = [](const std::string &pause, const std::string &park) {
        DynamicPrintConfig        config;
        ConfigSubstitutionContext context{ ForwardCompatibilitySubstitutionRule::Disable };
        config.set_deserialize("min_layer_time_pause", pause, context);
        config.set_deserialize("min_layer_time_pause_park", park, context);
        config.set_deserialize("min_layer_time_pause_park_x", "10", context);
        config.set_deserialize("min_layer_time_pause_park_y", "240.5", context);
        CHECK(config.empty());
        CHECK(context.substitutions.empty());
        return context.had_min_layer_time_pause;
    };
    CHECK_FALSE(load("0", "away"));
    CHECK_FALSE(load("0", "custom"));
    CHECK(load("12.5", "prime_tower"));
    // Even a value no version knew.
    CHECK(load("5", "somewhere"));
}

TEST_CASE("The list of changed settings loses the minimum layer time pause keys whole", "[Config][RemovedPause]")
{
    std::string key   = "different_settings_to_system";
    std::string value = "layer_height;min_layer_time_pause;min_layer_time_pause_park;min_layer_time_pause_park_x;min_layer_time_pause_park_y;wall_loops";
    PrintConfigDef::handle_legacy(key, value);
    CHECK(key == "different_settings_to_system");
    CHECK(value.find("pause") == std::string::npos);
    CHECK(value.find("_park") == std::string::npos);
    CHECK(value.find("layer_height;") == 0);
    CHECK(value.find(";wall_loops") != std::string::npos);
}

TEST_CASE("Preset and config files with the minimum layer time pause load", "[Config][RemovedPause]")
{
    SECTION("JSON, as presets and the command line's settings files")
    {
        const std::string path = scratch_file("removed_pause.json");
        write_file(path, "{\n \"type\": \"process\",\n \"name\": \"old\",\n \"from\": \"User\",\n \"layer_height\": \"0.24\",\n"
                         " \"min_layer_time_pause\": \"8\",\n \"min_layer_time_pause_park\": \"custom\",\n"
                         " \"min_layer_time_pause_park_x\": \"20\",\n \"min_layer_time_pause_park_y\": \"30\"\n}\n");
        DynamicPrintConfig                 config;
        ConfigSubstitutionContext          context{ ForwardCompatibilitySubstitutionRule::Disable };
        std::map<std::string, std::string> key_values;
        std::string                        reason;
        CHECK(config.load_from_json(path, context, true, key_values, reason) == 0);
        boost::filesystem::remove(path);
        CHECK(reason.empty());
        REQUIRE(config.has("layer_height"));
        CHECK(config.opt_float("layer_height") == Approx(0.24));
        CHECK(context.substitutions.empty());
        CHECK(context.had_min_layer_time_pause);
        check_gone(config);
    }
    SECTION("INI")
    {
        DynamicPrintConfig config;
        CHECK(config.load_from_ini_string("layer_height = 0.24\nmin_layer_time_pause = 8\nmin_layer_time_pause_park = custom\nmin_layer_time_pause_park_x = 20\n",
                                          ForwardCompatibilitySubstitutionRule::Disable).empty());
        REQUIRE(config.has("layer_height"));
        CHECK(config.opt_float("layer_height") == Approx(0.24));
        check_gone(config);
    }
}

TEST_CASE("An old project with the minimum layer time pause opens", "[3mf][Config][RemovedPause]")
{
    // Where the project has a pause above 0 ("" = nowhere: all are 0).
    const std::string where = GENERATE(as<std::string>(), "", "project", "object", "part", "range");
    CAPTURE(where);
    const auto old_values = [&where](auto &config, const std::string &place) {
        config.set_key_value("min_layer_time_pause", new ConfigOptionFloat(where == place ? 7.5 : 0.));
        config.set_key_value("min_layer_time_pause_park", new ConfigOptionString("custom"));
        config.set_key_value("min_layer_time_pause_park_x", new ConfigOptionFloat(12.));
        config.set_key_value("min_layer_time_pause_park_y", new ConfigOptionFloat(34.));
    };

    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "cube";
    ModelVolume *part   = object->add_volume(make_cube(20., 20., 20.));
    part->name          = "cube";
    ModelVolume *modifier = object->add_volume(make_cube(5., 5., 5.), ModelVolumeType::PARAMETER_MODIFIER);
    modifier->name        = "modifier";
    object->add_instance();
    old_values(object->config, "object");
    old_values(modifier->config, "part");
    DynamicPrintConfig range;
    range.set_key_value("layer_height", new ConfigOptionFloat(0.2));
    old_values(range, "range");
    object->layer_config_ranges[{ 0., 5. }].assign_config(range);
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    old_values(config, "project");

    const std::string path = scratch_file("removed_pause.3mf");
    StoreParams       params;
    params.path     = path.c_str();
    params.model    = &model;
    params.config   = &config;
    params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(params));

    Model                     loaded;
    DynamicPrintConfig        loaded_config;
    ConfigSubstitutionContext context{ ForwardCompatibilitySubstitutionRule::Enable };
    PlateDataPtrs             plates;
    std::vector<Preset *>     presets;
    bool                      is_bbl_3mf = false;
    Semver                    version;
    const bool ok = load_bbs_3mf(path.c_str(), &loaded_config, &context, &loaded, &plates, &presets, &is_bbl_3mf, &version, nullptr,
                                 LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence);
    release_PlateData_list(plates);
    for (Preset *preset : presets)
        delete preset;
    boost::filesystem::remove(path);
    REQUIRE(ok);

    for (const ConfigSubstitution &s : context.substitutions)
        if (s.opt_def != nullptr)
            CHECK(s.opt_def->opt_key.find("min_layer_time_pause") == std::string::npos);
    CHECK(context.had_min_layer_time_pause == !where.empty());
    check_gone(loaded_config);
    REQUIRE(loaded.objects.size() == 1);
    const ModelObject &o = *loaded.objects.front();
    check_gone(o.config);
    REQUIRE(o.volumes.size() == 2);
    for (const ModelVolume *volume : o.volumes)
        check_gone(volume->config);
    REQUIRE(o.layer_config_ranges.size() == 1);
    check_gone(o.layer_config_ranges.begin()->second);
}
