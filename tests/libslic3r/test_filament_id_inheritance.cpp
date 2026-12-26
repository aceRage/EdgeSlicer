// The filament_id of a system filament: its own, else the one inherited from its base (own bundle, then the
// OrcaFilamentLibrary), and its setting_id only when there is none. A Bambu AMS names a filament by filament_id
// ("GFA00"), so a preset holding its setting_id ("GFSA00") there is never found for a slot. Files and printers still
// hold ids written that way: PresetCollection::resolve_filament_id.
#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "../fff_print/test_data.hpp"

#include <boost/filesystem.hpp>

#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

struct ScratchDir
{
    fs::path root = edge_test::snorca_tests_dir() / fs::unique_path("filament_id_%%%%%%%%");
    ScratchDir() { fs::create_directories(root); }
    ~ScratchDir()
    {
        boost::system::error_code ec;
        fs::remove_all(root, ec);
    }
};

struct DataDirScope
{
    std::string saved = data_dir();
    explicit DataDirScope(const fs::path &dir) { set_data_dir(dir.string()); }
    ~DataDirScope() { set_data_dir(saved); }
};

void write_file(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path.string(), std::ios::binary) << content;
}

struct Fil
{
    std::string name, inherits, filament_id, setting_id;
    bool        instantiation = true;
};

void write_vendor(const fs::path &dir, const std::string &vendor, const std::vector<Fil> &filaments)
{
    std::ostringstream index;
    index << R"({"name":")" << vendor << R"(","version":"2.0.0.0","machine_model_list":[{"name":"M","sub_path":"machine/M.json"}],)"
          << R"("process_list":[],"machine_list":[],"filament_list":[)";
    for (size_t i = 0; i < filaments.size(); ++i) {
        const Fil &f = filaments[i];
        index << (i ? "," : "") << R"({"name":")" << f.name << R"(","sub_path":"filament/)" << f.name << R"(.json"})";
        std::ostringstream json;
        json << R"({"type":"filament","from":"system","name":")" << f.name << R"(","instantiation":")" << (f.instantiation ? "true" : "false") << '"';
        if (!f.inherits.empty())
            json << R"(,"inherits":")" << f.inherits << '"';
        if (!f.filament_id.empty())
            json << R"(,"filament_id":")" << f.filament_id << '"';
        if (!f.setting_id.empty())
            json << R"(,"setting_id":")" << f.setting_id << '"';
        json << R"(,"filament_flow_ratio":["0.98"]})";
        write_file(dir / vendor / "filament" / (f.name + ".json"), json.str());
    }
    index << "]}";
    write_file(dir / (vendor + ".json"), index.str());
    write_file(dir / vendor / "machine" / "M.json", R"({"name":"M","model_id":"M","nozzle_diameter":"0.4","family":"M"})");
}

std::string id_of(const PresetBundle &bundle, const std::string &name)
{
    const Preset *preset = const_cast<PresetCollection &>(bundle.filaments).find_preset(name, false, true);
    return preset == nullptr ? "(no such preset)" : preset->filament_id;
}

const char *const X1C       = "Bambu Lab X1 Carbon 0.4 nozzle";
const char *const U1        = "Snapmaker U1 (0.6 nozzle)";
const char *const PLA_BASIC = "Bambu PLA Basic @BBL X1C";

void write_user_filament(const fs::path &datadir, const std::string &name, const std::string &inherits, const std::string &filament_id,
                         const std::string &printer)
{
    write_file(datadir / PRESET_USER_DIR / DEFAULT_USER_FOLDER_NAME / PRESET_FILAMENT_NAME / (name + ".json"),
               R"({"type":"filament","from":"User","version":"2.0.0.0","name":")" + name + R"(","inherits":")" + inherits +
                   R"(","filament_id":")" + filament_id + R"(","filament_type":["PLA"],"compatible_printers":[")" + printer + R"("]})");
}

// This tree's library, BBL and Snapmaker profiles and four user filaments as 2.x saved them, loaded as the app does.
PresetBundle &shipped()
{
    static std::unique_ptr<PresetBundle> bundle = [] {
        const fs::path profiles = fs::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles";
        ScratchDir     scratch;
        for (const char *vendor : { PresetBundle::ORCA_FILAMENT_LIBRARY, "BBL", "Snapmaker" }) {
            const fs::path to = scratch.root / PRESET_SYSTEM_DIR;
            fs::create_directories(to);
            fs::copy_file(profiles / (std::string(vendor) + ".json"), to / (std::string(vendor) + ".json"));
            for (fs::recursive_directory_iterator it(profiles / vendor), end; it != end; ++it) {
                const fs::path target = to / fs::relative(it->path(), profiles);
                if (fs::is_directory(it->path()))
                    fs::create_directories(target);
                else if (it->path().extension() == ".json") {
                    fs::create_directories(target.parent_path());
                    fs::copy_file(it->path(), target);
                }
            }
        }
        write_user_filament(scratch.root, "Zz child", PLA_BASIC, "GFSA00", X1C);
        write_user_filament(scratch.root, "Zz detached", "", "GFSA00", X1C);
        write_user_filament(scratch.root, "Zz detached generic", "", "GFSL99", X1C);
        write_user_filament(scratch.root, "Zz own id", "", "P1234567", X1C);
        DataDirScope datadir(scratch.root);
        auto         b = std::make_unique<PresetBundle>();
        AppConfig    app_config;
        b->load_presets(app_config, ForwardCompatibilitySubstitutionRule::EnableSilent);
        return b;
    }();
    return *bundle;
}

void select_printer(PresetBundle &b, const std::string &printer)
{
    for (const Preset &p : b.filaments)
        const_cast<Preset &>(p).is_visible = true;
    Preset *preset = b.printers.find_preset(printer, false);
    REQUIRE(preset != nullptr);
    preset->is_visible = true;
    REQUIRE(b.printers.select_preset_by_name(printer, true));
    b.update_compatible(PresetSelectCompatibleType::Never);
}

DynamicPrintConfig slot(const std::string &filament_id, const std::string &type)
{
    DynamicPrintConfig tray;
    tray.set_key_value("filament_id", new ConfigOptionStrings{ filament_id });
    tray.set_key_value("filament_type", new ConfigOptionStrings{ type });
    tray.set_key_value("filament_colour", new ConfigOptionStrings{ "#00AE42" });
    tray.set_key_value("filament_multi_colors", new ConfigOptionStrings{});
    return tray;
}

} // namespace

TEST_CASE("A system filament's setting_id is its filament_id only when none is inherited", "[Preset][FilamentId]")
{
    ScratchDir   scratch;
    DataDirScope datadir(scratch.root);
    write_vendor(scratch.root, PresetBundle::ORCA_FILAMENT_LIBRARY, { { "Lib @base", "", "MATLIB", "", false } });
    write_vendor(scratch.root, "Ids", {
        { "A @base", "", "MATA", "", false },
        { "A @P1", "A @base", "", "SETA1" },
        { "A @P2", "A @base", "OWNA2", "SETA2" },
        // A base with a setting_id of its own hands on the id it inherits, not that setting_id.
        { "A2 @base", "A @base", "", "SETA2BASE", false },
        { "A2 @P1", "A2 @base", "", "SETA21" },
        { "A2 @P2", "A2 @base", "", "" },
        // Through a preset that is itself for one printer.
        { "A @P1 0.2", "A @P1", "", "SETA1_02" },
        { "Lib @P1", "Lib @base", "", "SETLIB1" },
        // Vendors that give setting ids only.
        { "Alone @P1", "", "", "SETALONE" },
        { "NoIds @base", "", "", "", false },
        { "NoIds @P1", "NoIds @base", "", "SETNO1" },
        { "SetBase @base", "", "", "SETBASE", false },
        { "SetBase @P1", "SetBase @base", "", "" },
    });
    PresetBundle library, bundle;
    library.load_vendor_configs_from_json(scratch.root.string(), PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                          ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle.load_vendor_configs_from_json(scratch.root.string(), "Ids", PresetBundle::LoadSystem,
                                         ForwardCompatibilitySubstitutionRule::EnableSilent, &library);

    CHECK(id_of(bundle, "A @P1") == "MATA");
    CHECK(id_of(bundle, "A @P2") == "OWNA2");
    CHECK(id_of(bundle, "A2 @P1") == "MATA");
    CHECK(id_of(bundle, "A2 @P2") == "MATA");
    CHECK(id_of(bundle, "A @P1 0.2") == "MATA");
    CHECK(id_of(bundle, "Lib @P1") == "MATLIB");
    CHECK(id_of(bundle, "Alone @P1") == "SETALONE");
    CHECK(id_of(bundle, "NoIds @P1") == "SETNO1");
    CHECK(id_of(bundle, "SetBase @P1") == "SETBASE");
}

TEST_CASE("Bambu's filaments carry the ids a Bambu AMS reports", "[Preset][FilamentId]")
{
    PresetBundle &b = shipped();
    CHECK(id_of(b, PLA_BASIC) == "GFA00");
    CHECK(id_of(b, "Bambu PLA Basic @BBL H2D") == "GFA00");
    CHECK(id_of(b, "Bambu PLA Basic @BBL H3C") == "GFA00");
    CHECK(id_of(b, "Generic PETG @BBL H2D") == "GFG99");
    CHECK(id_of(b, "Generic PLA") == "GFL99");

    size_t                   filaments = 0;
    std::vector<std::string> on_setting_id;
    for (const Preset &p : b.filaments)
        if (p.is_system && p.vendor != nullptr && p.vendor->id == "BBL") {
            ++filaments;
            if (p.filament_id.empty() || p.filament_id == p.setting_id)
                on_setting_id.push_back(p.name);
        }
    CHECK(filaments > 2000);
    CHECK(on_setting_id == std::vector<std::string>{});
}

TEST_CASE("AMS sync picks a slot's own filament, not the generic one of its type", "[Preset][FilamentId][AmsLookup]")
{
    PresetBundle &b = shipped();
    select_printer(b, X1C);

    // GFSA00 is what a slot reports that 2.x itself set.
    b.filament_ams_list.clear();
    b.filament_ams_list.emplace(0, slot("GFA00", "PLA"));
    b.filament_ams_list.emplace(1, slot("GFG99", "PETG"));
    b.filament_ams_list.emplace(2, slot(b.bambu_filament_id("GFSA00"), "PLA"));
    b.filament_ams_list.emplace(3, slot("GF_UNKNOWN", "PLA"));
    unsigned int unknowns = 0;
    REQUIRE(b.sync_ams_list(unknowns) == 4);
    CHECK(unknowns == 1);
    CHECK(b.filament_presets[0] == PLA_BASIC);
    CHECK(b.filament_presets[1] == "Generic PETG");
    CHECK(b.filament_presets[2] == PLA_BASIC);
    CHECK(b.filament_presets[3].rfind("Generic PLA", 0) == 0);
    b.filament_ams_list.clear();
}

TEST_CASE("A filament id saved by 2.x still finds its filament", "[Preset][FilamentId]")
{
    PresetBundle &b = shipped();

    SECTION("reported by a Bambu printer") {
        CHECK(b.bambu_filament_id("GFSA00") == "GFA00");
        CHECK(b.bambu_filament_id("GFSA00_12") == "GFA00");
        CHECK(b.bambu_filament_id("GFA00") == "GFA00");
        // Snapmaker's U1 filaments have this one as a filament_id of their own.
        CHECK(b.bambu_filament_id("GFSL99") == "GFL99");
        CHECK(b.bambu_filament_id("P1234567") == "P1234567");
        CHECK(b.bambu_filament_id("GF_UNKNOWN") == "GF_UNKNOWN");
        CHECK(b.bambu_filament_id("").empty());
        // One setting_id, three filaments: no guess.
        CHECK(b.bambu_filament_id("AliZPX1FSA04") == "AliZPX1FSA04");
    }

    SECTION("in a user preset") {
        CHECK(id_of(b, "Zz child") == "GFA00");
        CHECK(id_of(b, "Zz detached") == "GFA00");
        CHECK(id_of(b, "Zz detached generic") == "GFL99");
        CHECK(id_of(b, "Zz own id") == "P1234567");
    }

    SECTION("for the printers it is made for") {
        DynamicPrintConfig config;
        config.set_key_value("compatible_printers", new ConfigOptionStrings{ U1 });
        CHECK(b.filaments.resolve_saved_filament_id("GFSL99", nullptr, config) == "GFSL99");
        config.set_key_value("compatible_printers", new ConfigOptionStrings{ X1C });
        CHECK(b.filaments.resolve_saved_filament_id("GFSL99", nullptr, config) == "GFL99");
    }

    SECTION("in a project") {
        const Preset *parent = b.filaments.find_preset(PLA_BASIC, false, true);
        REQUIRE(parent != nullptr);
        DynamicPrintConfig config = parent->config;
        config.set_key_value("inherits", new ConfigOptionString(PLA_BASIC));
        config.option<ConfigOptionInts>("nozzle_temperature", true)->values = { 201 };
        PresetBundle       copy   = b;
        const Preset      *loaded = copy.filaments.load_external_preset("old.3mf", "old.3mf", "Not installed here", config, { "nozzle_temperature" },
                                                                    PresetCollection::LoadAndSelect::Never, Semver(), "GFSA00").first;
        REQUIRE(loaded != nullptr);
        REQUIRE(loaded->is_project_embedded);
        CHECK(loaded->filament_id == "GFA00");
    }
}
