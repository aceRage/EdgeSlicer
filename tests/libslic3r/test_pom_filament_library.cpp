// OrcaSlicer #18752: OrcaFilamentLibrary ships fdm_filament_pom and Generic POM @System.
// These cases load this tree's real library from resources/profiles and check the values a
// slice uses: type POM, density 1.42 g/cm3, 100 C beds, 230 C nozzle. filament_type is an
// open enum, so POM is kept even though it is not in the combo-box list.

#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <memory>
#include <sstream>
#include <string>

#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

struct LibraryTree
{
    std::string                   saved_data_dir;
    fs::path                      scratch;
    std::unique_ptr<PresetBundle> library;

    LibraryTree()
    {
        saved_data_dir = data_dir();
        scratch        = edge_test::snorca_tests_dir() / fs::unique_path("pom_library_%%%%%%%%");
        fs::create_directories(scratch);
        set_data_dir(scratch.string());
        const std::string profiles = (fs::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
        library                    = std::make_unique<PresetBundle>();
        library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
    }
    ~LibraryTree()
    {
        // Static destruction can run after the process temp tree is already gone.
        // set_data_dir() throws if it has to create a missing path, so restore only
        // when the saved directory still exists or its parents can be recreated.
        library.reset();
        boost::system::error_code ec;
        if (!saved_data_dir.empty()) {
            if (!fs::exists(saved_data_dir, ec))
                fs::create_directories(saved_data_dir, ec);
            if (fs::is_directory(saved_data_dir, ec) && !ec)
                set_data_dir(saved_data_dir);
        }
        fs::remove_all(scratch, ec);
    }
};

LibraryTree &tree()
{
    static LibraryTree instance;
    return instance;
}

Preset &generic_pom()
{
    Preset *preset = tree().library->filaments.find_preset("Generic POM @System", false);
    REQUIRE(preset != nullptr);
    return *preset;
}

int first_int(const Preset &preset, const char *key)
{
    const auto *opt = preset.config.option<ConfigOptionInts>(key);
    REQUIRE(opt != nullptr);
    REQUIRE_FALSE(opt->values.empty());
    return opt->get_at(0);
}

double first_float(const Preset &preset, const char *key)
{
    const auto *opt = preset.config.option<ConfigOptionFloats>(key);
    REQUIRE(opt != nullptr);
    REQUIRE_FALSE(opt->values.empty());
    return opt->get_at(0);
}

std::string first_string(const Preset &preset, const char *key)
{
    const auto *opt = preset.config.option<ConfigOptionStrings>(key);
    REQUIRE(opt != nullptr);
    REQUIRE_FALSE(opt->values.empty());
    return opt->get_at(0);
}

fs::path profiles_dir()
{
    return fs::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles";
}

nlohmann::json read_json(const fs::path &path)
{
    boost::nowide::ifstream in(path.string());
    REQUIRE(in.good());
    std::ostringstream buf;
    buf << in.rdbuf();
    return nlohmann::json::parse(buf.str());
}

} // namespace

TEST_CASE("OrcaFilamentLibrary loads Generic POM from fdm_filament_pom", "[Preset][POM]")
{
    Preset &pom = generic_pom();
    CHECK(pom.is_system);
    CHECK(pom.is_visible);
    CHECK(pom.filament_id == "OFk8aOAx");
    CHECK(pom.setting_id == "gR0mbbwtnznhjZaZ");
    CHECK(pom.m_from_orca_filament_lib);

    // Edge's vendor loader keeps JSON "inherits" in key_values and does not write it
    // back onto the loaded system preset, so Preset::inherits() is empty here.
    const fs::path generic_json = profiles_dir() / "OrcaFilamentLibrary" / "filament" / "Generic POM @System.json";
    const nlohmann::json generic = read_json(generic_json);
    REQUIRE(generic.contains("inherits"));
    CHECK(generic.at("inherits").get<std::string>() == "fdm_filament_pom");

    // instantiation false bases are kept in the inherit map, not as visible presets.
    CHECK(tree().library->filaments.find_preset("fdm_filament_pom", false) == nullptr);

    CHECK(fs::exists(profiles_dir() / "OrcaFilamentLibrary" / "filament" / "base" / "fdm_filament_pom.json"));
    CHECK(fs::exists(generic_json));
}

TEST_CASE("Generic POM keeps type density bed and nozzle temperatures", "[Preset][POM]")
{
    Preset &pom = generic_pom();

    CHECK(first_string(pom, "filament_type") == "POM");
    REQUIRE_THAT(first_float(pom, "filament_density"), Catch::Matchers::WithinAbs(1.42, 1e-6));

    CHECK(first_int(pom, "hot_plate_temp") == 100);
    CHECK(first_int(pom, "hot_plate_temp_initial_layer") == 100);
    CHECK(first_int(pom, "textured_plate_temp") == 100);
    CHECK(first_int(pom, "textured_plate_temp_initial_layer") == 100);
    CHECK(first_int(pom, "eng_plate_temp") == 100);
    CHECK(first_int(pom, "eng_plate_temp_initial_layer") == 100);
    CHECK(first_int(pom, "cool_plate_temp") == 0);
    CHECK(first_int(pom, "supertack_plate_temp") == 0);

    CHECK(first_int(pom, "nozzle_temperature") == 230);
    CHECK(first_int(pom, "nozzle_temperature_initial_layer") == 230);
    CHECK(first_int(pom, "nozzle_temperature_range_low") == 210);
    CHECK(first_int(pom, "nozzle_temperature_range_high") == 240);
    CHECK(first_int(pom, "temperature_vitrification") == 150);

    REQUIRE_THAT(first_float(pom, "filament_max_volumetric_speed"), Catch::Matchers::WithinAbs(4.0, 1e-6));
}

TEST_CASE("Generic POM density is what print weight uses", "[Preset][POM]")
{
    Preset &pom     = generic_pom();
    const double  density = first_float(pom, "filament_density");
    // G-code.cpp: weight_g = volume_mm3 * filament_density * 0.001. 1000 mm3 is 1 cm3.
    const double weight_g = 1000.0 * density * 0.001;
    REQUIRE_THAT(weight_g, Catch::Matchers::WithinAbs(1.42, 1e-6));
}

TEST_CASE("filament_type open enum still reports POM", "[Preset][POM][Config]")
{
    const ConfigOptionDef *def = print_config_def.get("filament_type");
    REQUIRE(def != nullptr);
    CHECK(def->gui_type == ConfigOptionDef::GUIType::f_enum_open);
    CHECK(std::find(def->enum_values.begin(), def->enum_values.end(), "POM") == def->enum_values.end());

    Preset &pom = generic_pom();
    std::string displayed;
    CHECK(pom.get_filament_type(displayed) == "POM");
    CHECK(displayed == "POM");
}

TEST_CASE("Generic PLA density stays the library PLA value", "[Preset][POM]")
{
    const Preset *pla = tree().library->filaments.find_preset("Generic PLA @System", false);
    REQUIRE(pla != nullptr);
    CHECK(first_string(*pla, "filament_type") == "PLA");
    REQUIRE_THAT(first_float(*pla, "filament_density"), Catch::Matchers::WithinAbs(1.24, 1e-6));
}
