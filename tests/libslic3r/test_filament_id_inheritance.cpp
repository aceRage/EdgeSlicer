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

namespace {

// An AMS with these slots, "" for an empty one, as Sidebar::build_filament_ams_list keys it.
void load_ams(PresetBundle &b, const std::vector<std::pair<std::string, std::string>> &slots)
{
    b.filament_ams_list.clear();
    for (size_t i = 0; i < slots.size(); ++i) {
        DynamicPrintConfig tray = slot(slots[i].first, slots[i].second);
        tray.set_key_value("tray_name", new ConfigOptionStrings{ "A" + std::to_string(i + 1) });
        // A colour of its own, to tell which slot a filament's colours came from.
        tray.set_key_value("filament_multi_colors", new ConfigOptionStrings{ "#00000" + std::to_string(i + 1) });
        b.filament_ams_list.emplace(int(i), std::move(tray));
    }
}

std::string type_of(PresetBundle &b, size_t filament)
{
    const Preset *preset = b.filaments.find_preset(b.filament_presets.at(filament), false, true);
    return preset == nullptr ? "no preset" : preset->config.opt_string("filament_type", 0u);
}

// The sidebar's sync button: "Sync" (only the changes) or "Resync".
std::vector<PresetBundle::AmsStandIn> press_sync(PresetBundle &b, std::string &record, bool resync, unsigned int &unknowns)
{
    std::vector<PresetBundle::AmsStandIn> stand_ins;
    unknowns = 0;
    b.mark_ams_changes(record, resync);
    REQUIRE(b.sync_ams_list(unknowns, &stand_ins) == b.filament_presets.size());
    record = b.ams_sync_record();
    CHECK(b.ams_multi_color_filment.size() == b.filament_presets.size());
    return stand_ins;
}

const std::pair<std::string, std::string> EMPTY{ "", "" }, PLA{ "GFA00", "PLA" }, PETG{ "GFG99", "PETG" }, ABS{ "GFB99", "ABS" };

} // namespace

TEST_CASE("AMS sync gives no slot a preset of another material", "[Preset][AmsLookup]")
{
    PresetBundle &b = shipped();
    select_printer(b, X1C);

    // Slot 2 (PETG) was emptied, slot 3 (PLA) has not changed and moves up to PETG's place in the project.
    b.filament_presets = { PLA_BASIC, "Generic PETG", PLA_BASIC };
    load_ams(b, { PLA, EMPTY, PLA });
    for (auto &entry : b.filament_ams_list)
        entry.second.set_key_value("filament_changed", new ConfigOptionBool{ false });
    unsigned int unknowns = 0;
    REQUIRE(b.sync_ams_list(unknowns) == 2);
    CHECK(type_of(b, 0) == "PLA");
    CHECK(type_of(b, 1) == "PLA");
    b.filament_ams_list.clear();
}

TEST_CASE("AMS sync of the changes keeps each slot's own preset when a slot is emptied or filled", "[Preset][AmsLookup]")
{
    PresetBundle &b = shipped();
    select_printer(b, X1C);
    std::string  record;
    unsigned int unknowns = 0;

    load_ams(b, { PLA, PETG, PLA, ABS });
    press_sync(b, record, true, unknowns);
    REQUIRE(b.filament_presets.size() == 4);
    CHECK(type_of(b, 1) == "PETG");
    CHECK(type_of(b, 3) == "ABS");
    // The user gives slot 3 a preset of their own.
    b.filament_presets[2] = "Zz own id";

    SECTION("a slot emptied, then filled with something else") {
        load_ams(b, { PLA, EMPTY, PLA, ABS });
        press_sync(b, record, false, unknowns);
        REQUIRE(b.filament_presets.size() == 3);
        CHECK(b.filament_presets[0] == PLA_BASIC);
        CHECK(b.filament_presets[1] == "Zz own id");
        CHECK(type_of(b, 2) == "ABS");
        CHECK(b.ams_multi_color_filment[1] == std::vector<std::string>{ "#000003" });

        load_ams(b, { PLA, ABS, PLA, ABS });
        press_sync(b, record, false, unknowns);
        REQUIRE(b.filament_presets.size() == 4);
        CHECK(type_of(b, 1) == "ABS");
        CHECK(b.filament_presets[2] == "Zz own id");
        CHECK(type_of(b, 3) == "ABS");
    }

    SECTION("the first slot emptied, the sync saved by an older version") {
        load_ams(b, { EMPTY, PETG, PLA, ABS });
        record = "GFA00,GFG99,GFA00,GFB99";
        press_sync(b, record, false, unknowns);
        REQUIRE(b.filament_presets.size() == 3);
        CHECK(type_of(b, 0) == "PETG");
        CHECK(b.filament_presets[1] == "Zz own id");
        CHECK(type_of(b, 2) == "ABS");
    }

    SECTION("an AMS more than at the last sync, saved by an older version: no slot is taken for another") {
        load_ams(b, { PETG, PLA, PETG, PLA, ABS });
        record = "GFA00,GFG99,GFA00,GFB99";
        press_sync(b, record, false, unknowns);
        REQUIRE(b.filament_presets.size() == 5);
        CHECK(type_of(b, 0) == "PETG");
        CHECK(b.filament_presets[1] == PLA_BASIC);
        CHECK(type_of(b, 2) == "PETG");
        CHECK(b.filament_presets[3] == PLA_BASIC);
        CHECK(type_of(b, 4) == "ABS");
    }

    SECTION("a filament removed from the project since") {
        b.filament_presets.erase(b.filament_presets.begin());
        load_ams(b, { PLA, PETG, PLA, ABS });
        press_sync(b, record, false, unknowns);
        REQUIRE(b.filament_presets.size() == 4);
        CHECK(type_of(b, 0) == "PLA");
        CHECK(type_of(b, 1) == "PETG");
        CHECK(type_of(b, 2) == "PLA");
        CHECK(type_of(b, 3) == "ABS");
    }

    SECTION("a preset of another material in an unchanged slot") {
        b.filament_presets[0] = "Generic PETG";
        load_ams(b, { PLA, PETG, PLA, ABS });
        press_sync(b, record, false, unknowns);
        CHECK(b.filament_presets[0] == PLA_BASIC);
        CHECK(b.filament_presets[2] == "Zz own id");
    }

    SECTION("Resync takes the AMS's own filament for every slot") {
        press_sync(b, record, true, unknowns);
        CHECK(b.filament_presets[2] == PLA_BASIC);
    }
    b.filament_ams_list.clear();
}

TEST_CASE("AMS sync keeps the user's preset of a related nylon", "[Preset][AmsLookup]")
{
    PresetBundle &b = shipped();
    select_printer(b, X1C);
    const Preset *nylon = nullptr;
    for (const Preset &f : b.filaments)
        if (nylon == nullptr && f.is_compatible && f.config.opt_string("filament_type", 0u) == "PA-CF")
            nylon = &f;
    REQUIRE(nylon != nullptr);
    b.filament_presets = { nylon->name };
    load_ams(b, { { "GF_UNKNOWN", "PA6-GF" } });
    const std::string record = b.ams_sync_record();
    b.mark_ams_changes(record, false);
    unsigned int unknowns = 0;
    REQUIRE(b.sync_ams_list(unknowns) == 1);
    CHECK(b.filament_presets[0] == nylon->name);
    CHECK(unknowns == 0);
    b.filament_ams_list.clear();
}

TEST_CASE("AMS sync puts a filament it does not know on a preset of its material, or says so", "[Preset][AmsLookup]")
{
    PresetBundle &b = shipped();
    select_printer(b, X1C);
    std::string  record;
    unsigned int unknowns = 0;
    b.filament_presets = { "Generic PETG", "Generic PETG", "Generic PETG", "Generic PETG" };

    // PLA-S has no preset by that name: PLA is its material. No preset is made of the last one.
    load_ams(b, { { "GF_UNKNOWN", "ABS" }, { "GF_UNKNOWN", "PLA-S" }, { "GF_UNKNOWN", "UNOBTAINIUM" }, PLA });
    const std::vector<PresetBundle::AmsStandIn> stand_ins = press_sync(b, record, true, unknowns);
    REQUIRE(b.filament_presets.size() == 4);
    CHECK(type_of(b, 0) == "ABS");
    CHECK(type_of(b, 1) == "PLA");
    CHECK(b.filament_presets[3] == PLA_BASIC);
    // Every slot keeps its own colours, the ones with a stand-in as well.
    for (size_t i = 0; i < 4; ++i)
        CHECK(b.ams_multi_color_filment[i] == std::vector<std::string>{ "#00000" + std::to_string(i + 1) });

    CHECK(unknowns == 3);
    REQUIRE(stand_ins.size() == 3);
    CHECK(stand_ins[0].slot == "A1");
    CHECK(stand_ins[0].same_material);
    CHECK(stand_ins[1].same_material);
    CHECK(stand_ins[2].slot == "A3");
    CHECK(stand_ins[2].filament_type == "UNOBTAINIUM");
    CHECK(stand_ins[2].preset == b.filament_presets[2]);
    CHECK_FALSE(stand_ins[2].same_material);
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
