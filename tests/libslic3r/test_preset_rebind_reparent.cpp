// A user process preset made on another printer's system process (the owner's "0.12 @U1 Medium - Pokeball
// Fast", saved on an X1C process with "compatible_printers": [], so listed for every printer) and a user
// preset built on it. The Save dialog can now bind a user preset to the current printer ("Use for every
// printer" unticked) and re-parent it onto a system process that fits the current printer, keeping every
// value it resolves to. Loading never writes the files.
#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>

namespace fs = boost::filesystem;
using namespace Slic3r;

namespace {

const std::string X1C        = "Bambu Lab X1 Carbon 0.4 nozzle";
const std::string U1         = "Snapmaker U1 (0.4 nozzle)";
const std::string H3C        = "Bambu Lab H3C 0.4 nozzle";
const std::string X1C_FINE   = "0.12mm Fine @BBL X1C";
const std::string U1_FINE    = "0.12mm Fine @Snapmaker U1";
const std::string U1_DETAIL  = "0.12mm Detail @Snapmaker U1";
const std::string U1_OPTIMAL = "0.16mm Optimal @Snapmaker U1";
const std::string U1_STD     = "0.20mm Standard @Snapmaker U1";
const std::string POKE_12    = "0.12 @U1 Medium - Pokeball Fast";
const std::string POKE_16    = "0.16 @U1 Medium - Pokeball Fast";

struct ScopedTemporaryDir
{
    fs::path root;
    ScopedTemporaryDir()
    {
        root = edge_test::snorca_tests_dir() / fs::unique_path("preset_rebind_%%%%%%%%");
        fs::create_directories(root);
    }
    ~ScopedTemporaryDir()
    {
        boost::system::error_code ec;
        fs::remove_all(root, ec);
    }
};

struct TestPrints : public PresetCollection
{
    TestPrints() : PresetCollection(Preset::TYPE_PRINT, Preset::print_options(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults())) {}
};

void add_system_process(PresetCollection &prints, const std::string &name, const std::string &printer,
                        const std::map<std::string, std::string> &values)
{
    DynamicPrintConfig config = prints.default_preset().config;
    for (const auto &kv : values)
        config.set_deserialize_strict(kv.first, kv.second);
    config.option<ConfigOptionStrings>("compatible_printers", true)->values = { printer };
    prints.load_preset("", name, config, false);
    Preset *preset     = prints.find_preset(name, false, true);
    preset->is_system  = true;
    preset->is_visible = true;
}

// Distinct values per parent, so a value taken from the wrong parent shows.
std::unique_ptr<TestPrints> make_prints(const fs::path &root)
{
    auto prints = std::make_unique<TestPrints>();
    add_system_process(*prints, X1C_FINE, X1C,
                       { { "layer_height", "0.12" }, { "wall_loops", "3" }, { "top_shell_layers", "5" }, { "sparse_infill_density", "15%" },
                         { "outer_wall_speed", "200" } });
    add_system_process(*prints, U1_FINE, U1,
                       { { "layer_height", "0.12" }, { "wall_loops", "2" }, { "top_shell_layers", "7" }, { "sparse_infill_density", "20%" },
                         { "outer_wall_speed", "150" } });
    add_system_process(*prints, U1_DETAIL, U1, { { "layer_height", "0.12" }, { "wall_loops", "4" } });
    add_system_process(*prints, U1_OPTIMAL, U1, { { "layer_height", "0.16" } });
    add_system_process(*prints, U1_STD, U1, { { "layer_height", "0.2" } });
    PresetsConfigSubstitutions substitutions;
    prints->load_presets(root.string(), PRESET_PRINT_NAME, substitutions, ForwardCompatibilitySubstitutionRule::EnableSilent);
    return prints;
}

fs::path write_user_process(const fs::path &root, const std::string &name, const std::string &body)
{
    const fs::path folder = root / PRESET_PRINT_NAME;
    fs::create_directories(folder);
    const fs::path file = folder / (name + ".json");
    std::ofstream(file.string()) << R"({"type":"process","name":")" << name << R"(","from":"User","version":"2.2.40.2",)" << body << '}';
    return file;
}

// The owner's two files, reduced: the 0.12 lists no printer (every printer), the 0.16 sets no list at all.
void write_owner_presets(const fs::path &root)
{
    write_user_process(root, POKE_12,
                       R"("inherits":")" + X1C_FINE + R"(","compatible_printers":[],"sparse_infill_density":"25%","print_settings_id":")" +
                           POKE_12 + R"(")");
    write_user_process(root, POKE_16, R"("inherits":")" + POKE_12 + R"(","layer_height":"0.16","print_settings_id":")" + POKE_16 + R"(")");
}

std::string read_bytes(const fs::path &file)
{
    std::ifstream in(file.string(), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

nlohmann::json read_json(const fs::path &file)
{
    boost::nowide::ifstream in(file.string());
    return nlohmann::json::parse(in);
}

struct TestPrinter
{
    Preset preset;
    explicit TestPrinter(const std::string &name) : preset(Preset::TYPE_PRINTER, name) { preset.is_system = true; }
    PresetWithVendorProfile with_vendor() const { return PresetWithVendorProfile(preset, nullptr); }
};

bool listed_on(const PresetCollection &prints, const std::string &name, const std::string &printer_name)
{
    const Preset *preset = prints.find_preset(name, false);
    REQUIRE(preset != nullptr);
    TestPrinter printer(printer_name);
    return is_compatible_with_printer(prints.get_preset_with_vendor_profile(*preset), printer.with_vendor());
}

std::vector<std::string> list_of(const PresetCollection &prints, const std::string &name)
{
    const auto *opt = prints.find_preset(name, false)->config.option<ConfigOptionStrings>("compatible_printers");
    return opt ? opt->values : std::vector<std::string>();
}

// Every key that differs, but the ones a re-parent or binding changes on purpose.
std::vector<std::string> value_differences(const DynamicPrintConfig &a, const DynamicPrintConfig &b)
{
    std::vector<std::string> out;
    for (const std::string &key : a.diff(b))
        if (key != "inherits" && key != "compatible_printers" && key != "compatible_printers_condition" && key != "print_settings_id")
            out.push_back(key);
    return out;
}

} // namespace

TEST_CASE("Loader today: the owner's presets show on every printer, the 0.16 through its user parent", "[Preset][PresetRebind]")
{
    ScopedTemporaryDir temp;
    write_owner_presets(temp.root);
    auto prints = make_prints(temp.root);

    const Preset *p12 = prints->find_preset(POKE_12, false);
    const Preset *p16 = prints->find_preset(POKE_16, false);
    REQUIRE(p12 != nullptr);
    REQUIRE(p16 != nullptr);
    // The 0.12's own empty list overrides its X1C parent's list: every printer.
    CHECK(Preset::fits_every_printer(p12->config));
    // The 0.16 starts from the 0.12's resolved config (its parent is found in a later loader round),
    // so it takes the empty list and the X1C values through the 0.12.
    CHECK(Preset::fits_every_printer(p16->config));
    CHECK(p16->config.opt_int("wall_loops") == 3);
    CHECK(p16->config.opt_float("layer_height") == Approx(0.16));
    CHECK(listed_on(*prints, POKE_12, H3C));
    CHECK(listed_on(*prints, POKE_16, H3C));

    // Re-parenting is offered for the 0.12 on the U1 (its system parent is X1C-only), not on the X1C, and
    // never for the 0.16 (its parent is a user preset, which decides its values).
    TestPrinter u1(U1), x1c(X1C);
    CHECK(prints->parent_misfits_printer(*p12, u1.with_vendor()));
    CHECK_FALSE(prints->parent_misfits_printer(*p12, x1c.with_vendor()));
    CHECK_FALSE(prints->parent_misfits_printer(*p16, u1.with_vendor()));
}

TEST_CASE("Loading user presets writes nothing", "[Preset][PresetRebind]")
{
    ScopedTemporaryDir temp;
    write_owner_presets(temp.root);
    const fs::path f12    = temp.root / PRESET_PRINT_NAME / (POKE_12 + ".json");
    const fs::path f16    = temp.root / PRESET_PRINT_NAME / (POKE_16 + ".json");
    const std::string b12 = read_bytes(f12);
    const std::string b16 = read_bytes(f16);
    const auto        t12 = fs::last_write_time(f12);
    {
        auto prints = make_prints(temp.root);
        prints->select_preset_by_name(POKE_12, true);
        TestPrinter u1(U1);
        prints->reparent_candidates(prints->get_edited_preset(), u1.with_vendor());
    }
    CHECK(read_bytes(f12) == b12);
    CHECK(read_bytes(f16) == b16);
    CHECK(fs::last_write_time(f12) == t12);
    // No other file appeared next to them.
    size_t files = 0;
    for (const auto &entry : fs::directory_iterator(temp.root / PRESET_PRINT_NAME))
        if (fs::is_regular_file(entry.path()))
            ++files;
    CHECK(files == 2);
}

TEST_CASE("Unticking \"Use for every printer\" binds a user process to the current printer", "[Preset][PresetRebind]")
{
    ScopedTemporaryDir temp;
    write_owner_presets(temp.root);
    auto prints = make_prints(temp.root);

    SECTION("Keep leaves the list as it is")
    {
        prints->select_preset_by_name(POKE_12, true);
        prints->save_current_preset(POKE_12, false, false, nullptr, nullptr, ProjectPresetPrinters::Keep, U1);
        CHECK(Preset::fits_every_printer(prints->find_preset(POKE_12, false)->config));
    }

    SECTION("ThisPrinter binds it, and its child follows")
    {
        prints->select_preset_by_name(POKE_12, true);
        prints->save_current_preset(POKE_12, false, false, nullptr, nullptr, ProjectPresetPrinters::ThisPrinter, U1);
        CHECK(list_of(*prints, POKE_12) == std::vector<std::string>{ U1 });
        CHECK(listed_on(*prints, POKE_12, U1));
        CHECK_FALSE(listed_on(*prints, POKE_12, H3C));
        // The 0.16 had no list of its own: it follows its parent in this session already.
        CHECK(list_of(*prints, POKE_16) == std::vector<std::string>{ U1 });
        CHECK_FALSE(listed_on(*prints, POKE_16, H3C));
        // Written to the 0.12's file only; the 0.16's file is untouched and takes the list from its parent.
        CHECK(read_json(temp.root / PRESET_PRINT_NAME / (POKE_12 + ".json"))["compatible_printers"] == nlohmann::json::array({ U1 }));
        CHECK_FALSE(read_json(temp.root / PRESET_PRINT_NAME / (POKE_16 + ".json")).contains("compatible_printers"));

        auto reloaded = make_prints(temp.root);
        CHECK(list_of(*reloaded, POKE_12) == std::vector<std::string>{ U1 });
        CHECK(list_of(*reloaded, POKE_16) == std::vector<std::string>{ U1 });
        CHECK_FALSE(listed_on(*reloaded, POKE_12, H3C));
        CHECK_FALSE(listed_on(*reloaded, POKE_16, H3C));

        // Ticking it again lists it for every printer.
        reloaded->select_preset_by_name(POKE_12, true);
        reloaded->save_current_preset(POKE_12, false, false, nullptr, nullptr, ProjectPresetPrinters::EveryPrinter);
        CHECK(Preset::fits_every_printer(reloaded->find_preset(POKE_12, false)->config));
        CHECK(listed_on(*reloaded, POKE_16, H3C));
    }

    SECTION("A child of a user preset can be bound on its own")
    {
        prints->select_preset_by_name(POKE_16, true);
        prints->save_current_preset(POKE_16, false, false, nullptr, nullptr, ProjectPresetPrinters::ThisPrinter, U1);
        CHECK(list_of(*prints, POKE_16) == std::vector<std::string>{ U1 });
        CHECK(Preset::fits_every_printer(prints->find_preset(POKE_12, false)->config));
        auto reloaded = make_prints(temp.root);
        CHECK(list_of(*reloaded, POKE_16) == std::vector<std::string>{ U1 });
        CHECK(reloaded->find_preset(POKE_16, false)->inherits() == POKE_12);
    }

    SECTION("ThisPrinter without a printer name changes nothing")
    {
        prints->select_preset_by_name(POKE_12, true);
        prints->save_current_preset(POKE_12, false, false, nullptr, nullptr, ProjectPresetPrinters::ThisPrinter, "");
        CHECK(Preset::fits_every_printer(prints->find_preset(POKE_12, false)->config));
    }
}

TEST_CASE("Re-parent candidates: same layer height, then the parent's quality name", "[Preset][PresetRebind]")
{
    ScopedTemporaryDir temp;
    write_owner_presets(temp.root);
    auto prints = make_prints(temp.root);
    TestPrinter u1(U1);

    const auto c12 = prints->reparent_candidates(*prints->find_preset(POKE_12, false), u1.with_vendor());
    REQUIRE(c12.size() == 4);
    CHECK(c12[0]->name == U1_FINE);   // 0.12, "0.12mm Fine" like the X1C parent
    CHECK(c12[1]->name == U1_DETAIL); // 0.12, another quality name
    CHECK(c12[2]->name == U1_OPTIMAL);
    CHECK(c12[3]->name == U1_STD);

    const auto c16 = prints->reparent_candidates(*prints->find_preset(POKE_16, false), u1.with_vendor());
    REQUIRE_FALSE(c16.empty());
    CHECK(c16[0]->name == U1_OPTIMAL);
}

TEST_CASE("Re-parenting keeps the resolved config identical", "[Preset][PresetRebind]")
{
    ScopedTemporaryDir temp;
    write_owner_presets(temp.root);
    auto prints = make_prints(temp.root);
    const DynamicPrintConfig before12 = prints->find_preset(POKE_12, false)->config;
    const DynamicPrintConfig before16 = prints->find_preset(POKE_16, false)->config;
    // The U1 parent differs from the X1C parent on these, so the test would see a value taken from it.
    REQUIRE(before12.opt_int("wall_loops") == 3);
    REQUIRE(before12.opt_int("top_shell_layers") == 5);

    prints->select_preset_by_name(POKE_12, true);
    prints->save_current_preset(POKE_12, false, false, nullptr, nullptr, ProjectPresetPrinters::ThisPrinter, U1, U1_FINE);

    const Preset *p12 = prints->find_preset(POKE_12, false);
    CHECK(p12->inherits() == U1_FINE);
    CHECK(value_differences(before12, p12->config).empty());
    CHECK(list_of(*prints, POKE_12) == std::vector<std::string>{ U1 });
    TestPrinter u1(U1);
    CHECK_FALSE(prints->parent_misfits_printer(*p12, u1.with_vendor()));

    // The file holds the difference to the U1 parent: the X1C values it kept, and its own.
    const nlohmann::json j = read_json(temp.root / PRESET_PRINT_NAME / (POKE_12 + ".json"));
    CHECK(j["inherits"] == U1_FINE);
    CHECK(j.contains("wall_loops"));
    CHECK(j.contains("top_shell_layers"));
    CHECK(j.contains("outer_wall_speed"));
    CHECK(j.contains("sparse_infill_density"));
    CHECK_FALSE(j.contains("layer_height")); // the same in both parents

    // A fresh start resolves both presets to the very same values.
    auto reloaded = make_prints(temp.root);
    const Preset *r12 = reloaded->find_preset(POKE_12, false);
    const Preset *r16 = reloaded->find_preset(POKE_16, false);
    REQUIRE(r12 != nullptr);
    REQUIRE(r16 != nullptr);
    CHECK(r12->inherits() == U1_FINE);
    CHECK(value_differences(before12, r12->config).empty());
    CHECK(value_differences(before16, r16->config).empty());
    CHECK(r16->inherits() == POKE_12);
    CHECK(list_of(*reloaded, POKE_16) == std::vector<std::string>{ U1 });
    CHECK_FALSE(listed_on(*reloaded, POKE_12, H3C));
    CHECK_FALSE(listed_on(*reloaded, POKE_16, H3C));
    CHECK(listed_on(*reloaded, POKE_12, U1));
}

TEST_CASE("A parent that already fits still offers candidates, minus the parent itself", "[Preset][PresetRebind]")
{
    ScopedTemporaryDir temp;
    write_user_process(temp.root, "OnU1", R"("inherits":")" + U1_FINE + R"(","wall_loops":"6","sparse_infill_density":"33%")");
    write_user_process(temp.root, "OnX1C", R"("inherits":")" + X1C_FINE + R"(","wall_loops":"5")");
    auto prints = make_prints(temp.root);
    TestPrinter u1(U1), x1c(X1C);
    const Preset *on_u1  = prints->find_preset("OnU1", false);
    const Preset *on_x1c = prints->find_preset("OnX1C", false);
    REQUIRE(on_u1 != nullptr);
    REQUIRE(on_x1c != nullptr);

    // The parent fits the printer: not a misfit, yet the other U1 processes are offered, never the parent.
    CHECK_FALSE(prints->parent_misfits_printer(*on_u1, u1.with_vendor()));
    const auto candidates = prints->reparent_candidates(*on_u1, u1.with_vendor());
    REQUIRE(candidates.size() == 3);
    CHECK(candidates[0]->name == U1_DETAIL); // same 0.12 layer height first
    CHECK(candidates[1]->name == U1_OPTIMAL);
    CHECK(candidates[2]->name == U1_STD);
    for (const Preset *c : candidates)
        CHECK(c->name != U1_FINE);

    // The only system process the X1C accepts is its own parent: nothing to offer.
    CHECK(prints->reparent_candidates(*on_x1c, x1c.with_vendor()).empty());

    // Round trip: switching a fitting parent keeps the resolved config identical, on disk and reloaded.
    const DynamicPrintConfig before = on_u1->config;
    REQUIRE(before.opt_int("wall_loops") == 6);
    prints->select_preset_by_name("OnU1", true);
    prints->save_current_preset("OnU1", false, false, nullptr, nullptr, ProjectPresetPrinters::Keep, U1, U1_DETAIL);
    CHECK(prints->find_preset("OnU1", false)->inherits() == U1_DETAIL);
    CHECK(value_differences(before, prints->find_preset("OnU1", false)->config).empty());
    CHECK(read_json(temp.root / PRESET_PRINT_NAME / "OnU1.json")["inherits"] == U1_DETAIL);

    auto reloaded = make_prints(temp.root);
    const Preset *r = reloaded->find_preset("OnU1", false);
    REQUIRE(r != nullptr);
    CHECK(r->inherits() == U1_DETAIL);
    CHECK(value_differences(before, r->config).empty());
    // Now the old parent is a candidate and the new one is not.
    const auto after = reloaded->reparent_candidates(*r, u1.with_vendor());
    CHECK(after.size() == 3);
    for (const Preset *c : after)
        CHECK(c->name != U1_DETAIL);
}

namespace {
struct TestPrinters : public PresetCollection
{
    TestPrinters() : PresetCollection(Preset::TYPE_PRINTER, Preset::printer_options(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults())) {}
};

void add_printer(PresetCollection &printers, const std::string &name, const std::string &inherits, bool system)
{
    DynamicPrintConfig config = printers.default_preset().config;
    if (!inherits.empty())
        config.option<ConfigOptionString>("inherits", true)->value = inherits;
    printers.load_preset("", name, config, false);
    Preset *preset    = printers.find_preset(name, false, true);
    preset->is_system = system;
    preset->is_visible = true;
}
} // namespace

TEST_CASE("A user printer made from a system printer resolves to it for re-parenting and binding", "[Preset][PresetRebind]")
{
    const std::string copy_name = U1 + " - Copy";
    const std::string copy2_name = U1 + " - Copy - Copy";
    TestPrinters      printers;
    add_printer(printers, U1, "", true);
    add_printer(printers, X1C, "", true);
    add_printer(printers, copy_name, U1, false);
    add_printer(printers, copy2_name, copy_name, false);

    ScopedTemporaryDir temp;
    write_owner_presets(temp.root);
    auto prints = make_prints(temp.root);
    const Preset *p12 = prints->find_preset(POKE_12, false);
    REQUIRE(p12 != nullptr);

    for (const std::string &name : { copy_name, copy2_name }) {
        INFO("printer " << name);
        printers.select_preset_by_name(name, true);
        // "Use for every printer" unticked binds to the system base, never the "- Copy".
        CHECK(printers.get_selected_preset_base().name == U1);
        const PresetWithVendorProfile printer = printers.get_edited_preset_with_vendor_profile();
        // The X1C parent is a misfit and the U1 processes are offered, as on the system printer itself.
        CHECK(prints->parent_misfits_printer(*p12, printer));
        const auto candidates = prints->reparent_candidates(*p12, printer);
        REQUIRE(candidates.size() == 4);
        CHECK(candidates[0]->name == U1_FINE);
        // A user process that fits every printer is listed for the copy too.
        CHECK(is_compatible_with_printer(prints->get_preset_with_vendor_profile(*p12), printer));
    }

    // Saved with the box unticked from the copy: bound to the system printer's name.
    printers.select_preset_by_name(copy_name, true);
    prints->select_preset_by_name(POKE_12, true);
    prints->save_current_preset(POKE_12, false, false, nullptr, nullptr, ProjectPresetPrinters::ThisPrinter,
                               printers.get_selected_preset_base().name, U1_FINE);
    CHECK(list_of(*prints, POKE_12) == std::vector<std::string>{ U1 });
    CHECK(prints->find_preset(POKE_12, false)->inherits() == U1_FINE);
    CHECK(is_compatible_with_printer(prints->get_preset_with_vendor_profile(*prints->find_preset(POKE_12, false)),
                                     printers.get_edited_preset_with_vendor_profile()));
}

TEST_CASE("Re-parent candidates do not depend on the preset's own printer binding", "[Preset][PresetRebind]")
{
    const std::string copy_name = U1 + " - Copy";
    TestPrinters      printers;
    add_printer(printers, U1, "", true);
    add_printer(printers, copy_name, U1, false);
    printers.select_preset_by_name(copy_name, true);
    const PresetWithVendorProfile printer = printers.get_edited_preset_with_vendor_profile();

    ScopedTemporaryDir temp;
    const std::string  parent = R"("inherits":")" + X1C_FINE + R"(",)";
    write_user_process(temp.root, "EveryPrinter", parent + R"("compatible_printers":[])");
    write_user_process(temp.root, "ThisPrinter", parent + R"("compatible_printers":[")" + U1 + R"("])");
    write_user_process(temp.root, "OtherPrinter", parent + R"("compatible_printers":[")" + H3C + R"("])");
    write_user_process(temp.root, "Follows", parent + R"("wall_loops":"6")");
    auto prints = make_prints(temp.root);

    for (const char *name : { "EveryPrinter", "ThisPrinter", "OtherPrinter", "Follows" }) {
        INFO("binding of " << name);
        const Preset *p = prints->find_preset(name, false);
        REQUIRE(p != nullptr);
        CHECK(prints->parent_misfits_printer(*p, printer));
        const auto candidates = prints->reparent_candidates(*p, printer);
        REQUIRE(candidates.size() == 4);
        CHECK(candidates[0]->name == U1_FINE);
    }
}

TEST_CASE("Re-parenting a preset that followed its parent's printers follows the new parent's", "[Preset][PresetRebind]")
{
    ScopedTemporaryDir temp;
    // No list of its own: it is listed for the X1C, like its parent.
    write_user_process(temp.root, "Follower", R"("inherits":")" + X1C_FINE + R"(","wall_loops":"6")");
    auto prints = make_prints(temp.root);
    REQUIRE(list_of(*prints, "Follower") == std::vector<std::string>{ X1C });
    const DynamicPrintConfig before = prints->find_preset("Follower", false)->config;

    prints->select_preset_by_name("Follower", true);
    prints->save_current_preset("Follower", false, false, nullptr, nullptr, ProjectPresetPrinters::Keep, U1, U1_FINE);
    CHECK(list_of(*prints, "Follower") == std::vector<std::string>{ U1 });
    CHECK(value_differences(before, prints->find_preset("Follower", false)->config).empty());

    auto reloaded = make_prints(temp.root);
    CHECK(list_of(*reloaded, "Follower") == std::vector<std::string>{ U1 });
    CHECK(value_differences(before, reloaded->find_preset("Follower", false)->config).empty());
    // It followed its parent, so the file needs no list of its own.
    CHECK_FALSE(read_json(temp.root / PRESET_PRINT_NAME / "Follower.json").contains("compatible_printers"));
}

TEST_CASE("Re-parenting ignores a parent that is not a system preset, and detach wins", "[Preset][PresetRebind]")
{
    ScopedTemporaryDir temp;
    write_owner_presets(temp.root);
    auto prints = make_prints(temp.root);

    prints->select_preset_by_name(POKE_16, true);
    prints->save_current_preset(POKE_16, false, false, nullptr, nullptr, ProjectPresetPrinters::Keep, U1, POKE_12);
    CHECK(prints->find_preset(POKE_16, false)->inherits() == POKE_12);

    prints->select_preset_by_name(POKE_12, true);
    prints->save_current_preset(POKE_12, true, false, nullptr, nullptr, ProjectPresetPrinters::Keep, U1, U1_FINE);
    CHECK(prints->find_preset(POKE_12, false)->inherits().empty());
}

namespace {

// The shipped BBL and Snapmaker system profiles (system presets only, no data dir of the user's).
PresetBundle &shipped_vendor(const std::string &vendor)
{
    static std::map<std::string, std::unique_ptr<PresetBundle>> bundles;
    static std::unique_ptr<PresetBundle>                        library;
    auto it = bundles.find(vendor);
    if (it != bundles.end())
        return *it->second;
    const std::string saved_data_dir = data_dir();
    const fs::path    scratch        = edge_test::snorca_tests_dir() / fs::unique_path("preset_rebind_vendor_%%%%%%%%");
    fs::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (fs::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    if (!library) {
        library = std::make_unique<PresetBundle>();
        library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
    }
    auto bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    boost::system::error_code ec;
    fs::remove_all(scratch, ec);
    return *(bundles[vendor] = std::move(bundle));
}

void add_shipped_process(PresetCollection &prints, const Preset &shipped)
{
    prints.load_preset("", shipped.name, shipped.config, false);
    Preset *preset     = prints.find_preset(shipped.name, false, true);
    preset->is_system  = true;
    preset->is_visible = true;
}

} // namespace

TEST_CASE("Re-parenting an X1C-based process onto a shipped U1 process keeps every value", "[Preset][PresetRebind][slow]")
{
    PresetBundle &bbl       = shipped_vendor("BBL");
    PresetBundle &snapmaker = shipped_vendor("Snapmaker");
    const Preset *x1c_fine  = bbl.prints.find_preset(X1C_FINE, false);
    const Preset *u1_printer = snapmaker.printers.find_preset(U1, false);
    REQUIRE(x1c_fine != nullptr);
    REQUIRE(u1_printer != nullptr);

    ScopedTemporaryDir temp;
    // Shaped like the owner's 0.12: an X1C parent, every printer, two-variant (Standard / High Flow) vectors.
    write_user_process(temp.root, POKE_12,
                       R"("inherits":")" + X1C_FINE + R"(","compatible_printers":[],"default_acceleration":["10000","6000"],)"
                       R"("bridge_speed":["50","30"],"bottom_shell_layers":"3","sparse_infill_density":"25%")");
    write_user_process(temp.root, POKE_16, R"("inherits":")" + POKE_12 + R"(","layer_height":"0.16","wall_loops":"2")");

    auto load = [&]() {
        auto prints = std::make_unique<TestPrints>();
        add_shipped_process(*prints, *x1c_fine);
        for (const Preset &p : snapmaker.prints.get_presets())
            if (p.is_system && is_compatible_with_printer(snapmaker.prints.get_preset_with_vendor_profile(p),
                                                          snapmaker.printers.get_preset_with_vendor_profile(*u1_printer)))
                add_shipped_process(*prints, p);
        PresetsConfigSubstitutions substitutions;
        prints->load_presets(temp.root.string(), PRESET_PRINT_NAME, substitutions, ForwardCompatibilitySubstitutionRule::EnableSilent);
        return prints;
    };
    auto prints = load();
    const PresetWithVendorProfile printer(*u1_printer, nullptr);
    const Preset *p12 = prints->find_preset(POKE_12, false);
    REQUIRE(p12 != nullptr);
    REQUIRE(prints->find_preset(POKE_16, false) != nullptr);
    REQUIRE(prints->parent_misfits_printer(*p12, printer));
    const auto candidates = prints->reparent_candidates(*p12, printer);
    REQUIRE_FALSE(candidates.empty());
    const std::string new_parent = candidates.front()->name;
    CHECK(candidates.front()->config.opt_float("layer_height") == Approx(0.12));
    INFO("re-parented onto " << new_parent);

    const DynamicPrintConfig before12 = p12->config;
    const DynamicPrintConfig before16 = prints->find_preset(POKE_16, false)->config;
    prints->select_preset_by_name(POKE_12, true);
    prints->save_current_preset(POKE_12, false, false, nullptr, nullptr, ProjectPresetPrinters::ThisPrinter, U1, new_parent);

    auto reloaded = load();
    const Preset *r12 = reloaded->find_preset(POKE_12, false);
    const Preset *r16 = reloaded->find_preset(POKE_16, false);
    REQUIRE(r12 != nullptr);
    REQUIRE(r16 != nullptr);
    CHECK(r12->inherits() == new_parent);
    CHECK(value_differences(before12, r12->config).empty());
    CHECK(value_differences(before16, r16->config).empty());
    CHECK_FALSE(reloaded->parent_misfits_printer(*r12, printer));
    CHECK(is_compatible_with_printer(reloaded->get_preset_with_vendor_profile(*r12), printer));
    CHECK(is_compatible_with_printer(reloaded->get_preset_with_vendor_profile(*r16), printer));
    CHECK_FALSE(listed_on(*reloaded, POKE_12, H3C));
    CHECK_FALSE(listed_on(*reloaded, POKE_16, H3C));
}
