// Copied printers keep receiving the machine G-code updates Edge ships (PresetGcodeSync, PR 1 of
// tests/design_printer_gcode_sync.md): normalisation, line similarity, the line diff3, the field
// classification, the shipped history files, and the silent follow at user-preset load. PR 2: the
// required-placeholder table, the base hash in a printer's .info, and the 3MF project check.
//
// Fixtures (tests/data/gcode_sync):
//   u1_copy_start_gcode.txt   the owner's "Snapmaker U1 (0.4 nozzle) - Copy" start G-code: the
//                             parent's text of early 2026 with trailing spaces and one added line
//   u1_start_gcode_base.txt   that parent text, as the shipped history holds it
//   u1_start_gcode_main.txt   the U1 0.4 start G-code on main, 2026-11-30
//   u1_start_gcode_pr1273.txt the same with PR #1273's bed_leveling_extruder placeholder
// Every file the tests write goes to a temp folder; the data dir points there while a bundle loads.

#include <catch2/catch.hpp>

#include <algorithm>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <boost/filesystem.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/RequiredPlaceholders.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PrintBase.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PresetGcodeSync.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

using namespace Slic3r;
using namespace Slic3r::GcodeSync;
namespace fs = boost::filesystem;

namespace {

std::string read_text(const fs::path &path)
{
    std::ifstream f(path.string(), std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void write_text(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path.string(), std::ios::binary) << content;
}

std::string fixture(const std::string &name)
{
    const std::string text = read_text(fs::path(TEST_DATA_DIR) / "gcode_sync" / name);
    REQUIRE_FALSE(text.empty());
    return text;
}

fs::path source_resources() { return fs::path(TEST_DATA_DIR) / ".." / ".." / "resources"; }

// JSON string escaping for the synthetic preset files.
std::string json_str(const std::string &s)
{
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\')
            out += '\\';
        if (c == '\n')
            out += "\\n";
        else
            out += c;
    }
    return out + "\"";
}

struct ScratchDir
{
    fs::path root;
    ScratchDir() : root(fs::temp_directory_path() / fs::unique_path("edge_gcodesync_%%%%-%%%%-%%%%")) { fs::create_directories(root); }
    ~ScratchDir()
    {
        boost::system::error_code ec;
        fs::remove_all(root, ec);
    }
};

// Restores data_dir() whatever happens in the test.
struct DataDirGuard
{
    std::string saved;
    explicit DataDirGuard(const fs::path &dir) : saved(data_dir()) { set_data_dir(dir.string()); }
    ~DataDirGuard() { set_data_dir(saved); }
};

} // namespace

TEST_CASE("G-code sync: normalisation", "[GcodeSync]")
{
    CHECK(normalise("G28\r\nG1 X0  \r\n\r\n\n") == "G28\nG1 X0");
    CHECK(normalise("") == "");
    CHECK(normalise("\n\n") == "");
    CHECK(normalise("A\t\nB") == "A\nB");
    CHECK(text_hash("G28\r\nM104 S200 \n") == text_hash("G28\nM104 S200"));
    CHECK(text_hash("G28\nM104 S200") != text_hash("G28\nM104 S210"));

    SECTION("escaped and real newlines in a profile decode to one value") {
        // A profile stores the start G-code either way (the U1 0.4 did both in 2026).
        ConfigOptionString escaped, real;
        REQUIRE(escaped.deserialize("G28\\nM104 S200\\n"));
        REQUIRE(real.deserialize("G28\nM104 S200\n"));
        CHECK(escaped.value == real.value);
        CHECK(text_hash(escaped.value) == text_hash(real.value));
    }
}

TEST_CASE("G-code sync: line similarity", "[GcodeSync]")
{
    CHECK(line_similarity("A\nB\nC", "A\nB\nC") == 1.);
    CHECK(line_similarity("", "") == 1.);
    CHECK(line_similarity("A\nB", "C\nD") == 0.);
    CHECK_THAT(line_similarity("A\nB\nC\nD", "A\nB\nX\nD"), Catch::Matchers::WithinAbs(0.75, 1e-12));
    CHECK_THAT(line_similarity("A\nB", "A\nB\nC\nD"), Catch::Matchers::WithinAbs(2. * 2. / 6., 1e-12));
    CHECK(changed_line_count("A\nB\nC", "A\nX\nC\nD") == 2);
    CHECK(changed_line_count("A\nB", "A\nB") == 0);
}

TEST_CASE("G-code sync: line diff3", "[GcodeSync]")
{
    const std::string base = "L1\nL2\nL3\nL4\nL5";

    SECTION("changes on different lines merge") {
        const Diff3Result r = diff3(base, "L1\nUSER\nL3\nL4\nL5", "L1\nL2\nL3\nL4\nEDGE");
        CHECK(r.clean);
        CHECK(r.merged == "L1\nUSER\nL3\nL4\nEDGE");
        CHECK(r.ours_changed == 1);
        CHECK(r.theirs_changed == 1);
    }
    SECTION("a line added at the end and a line inserted near the top") {
        const Diff3Result r = diff3(base, base + "\nUSER", "L1\nEDGE\nL2\nL3\nL4\nL5");
        CHECK(r.clean);
        CHECK(r.merged == "L1\nEDGE\nL2\nL3\nL4\nL5\nUSER");
    }
    SECTION("the same change on both sides applies once") {
        const Diff3Result r = diff3(base, "L1\nL2\nNEW\nL4\nL5", "L1\nL2\nNEW\nL4\nL5");
        CHECK(r.clean);
        CHECK(r.merged == "L1\nL2\nNEW\nL4\nL5");
    }
    SECTION("different changes to one line conflict") {
        const Diff3Result r = diff3(base, "L1\nL2\nUSER\nL4\nL5", "L1\nL2\nEDGE\nL4\nL5");
        CHECK_FALSE(r.clean);
        CHECK(r.conflicts == 1);
        CHECK(r.merged.find("<<<<<<< yours\nUSER\n=======\nEDGE\n>>>>>>> system") != std::string::npos);
    }
    SECTION("changes on adjacent lines conflict, as in git") {
        const Diff3Result r = diff3(base, "L1\nUSER\nL3\nL4\nL5", "L1\nL2\nEDGE\nL4\nL5");
        CHECK_FALSE(r.clean);
    }
    SECTION("a deletion on one side and an edit elsewhere") {
        const Diff3Result r = diff3(base, "L1\nL3\nL4\nL5", "L1\nL2\nL3\nL4\nL5\nEDGE");
        CHECK(r.clean);
        CHECK(r.merged == "L1\nL3\nL4\nL5\nEDGE");
    }
    SECTION("empty base") {
        CHECK(diff3("", "A", "").merged == "A");
        CHECK(diff3("", "", "B").merged == "B");
        CHECK(diff3("", "A", "A").clean);
        CHECK_FALSE(diff3("", "A", "B").clean);
    }
    SECTION("nothing changed") {
        const Diff3Result r = diff3(base, base, base);
        CHECK(r.clean);
        CHECK(r.merged == base);
        CHECK(r.ours_changed == 0);
        CHECK(r.theirs_changed == 0);
    }
}

TEST_CASE("G-code sync: classification", "[GcodeSync]")
{
    std::string v1, v2, current;
    for (int i = 0; i < 20; ++i) {
        v1 += "G1 X" + std::to_string(i) + "\n";
        v2 += "G1 X" + std::to_string(i) + (i == 10 ? " ; v2" : "") + "\n";
        current += "G1 X" + std::to_string(i) + (i == 10 ? " ; v2" : "") + (i == 18 ? " ; v3" : "") + "\n";
    }
    const std::vector<std::string> history = { normalise(v1), normalise(v2), normalise(current) };

    SECTION("equal to the current text: follows") {
        CHECK(classify("machine_start_gcode", current, current, history).state == State::Follows);
        // Trailing spaces and CRLF do not make an edit.
        std::string crlf = current;
        for (size_t p = crlf.find('\n'); p != std::string::npos; p = crlf.find('\n', p + 3))
            crlf.replace(p, 1, " \r\n");
        CHECK(classify("machine_start_gcode", crlf, current, history).state == State::Follows);
    }
    SECTION("an earlier shipped text, unedited: stale") {
        CHECK(classify("machine_start_gcode", v1, current, history).state == State::Stale);
        CHECK(classify("machine_start_gcode", v2 + "\n\n", current, history).state == State::Stale);
    }
    SECTION("an edit of an earlier text: update available, merged") {
        const std::string user = v1 + "M117 mine\n";
        const FieldStatus st   = classify("machine_start_gcode", user, current, history);
        REQUIRE(st.state == State::UpdateAvailable);
        CHECK(st.clean);
        CHECK(st.base == normalise(v1));
        CHECK(st.merged == current + "M117 mine\n");
        CHECK(st.edge_lines == 2);
        CHECK(st.user_lines == 1);
    }
    SECTION("an edit of the current text: up to date") {
        const FieldStatus st = classify("machine_start_gcode", current + "M117 mine\n", current, history);
        CHECK(st.state == State::UpToDate);
        CHECK(st.system_lines == 1); // "Edited: 1 change from system defaults."
    }
    SECTION("an edit that already holds Edge's change: up to date") {
        std::string user = v1;
        user.replace(user.find("G1 X10\n"), 7, "G1 X10 ; v2\n");
        user.replace(user.find("G1 X18\n"), 7, "G1 X18 ; v3\n");
        user += "M117 mine\n";
        CHECK(classify("machine_start_gcode", user, current, history).state == State::UpToDate);
    }
    SECTION("nothing like the parent's texts: custom") {
        const FieldStatus st = classify("machine_start_gcode", "M117 custom\nG28\nG29\n", current, history);
        CHECK(st.state == State::Custom);
        CHECK(st.similarity < CUSTOM_THRESHOLD);
    }
    SECTION("a conflicting edit is offered, but not clean") {
        std::string user = v1;
        user.replace(user.find("G1 X18\n"), 7, "G1 X18 F3000\n");
        const FieldStatus st = classify("machine_start_gcode", user, current, history);
        REQUIRE(st.state == State::UpdateAvailable);
        CHECK_FALSE(st.clean);
    }
    SECTION("without a history the current text is the only base") {
        CHECK(classify("machine_start_gcode", current + "M117 mine\n", current, {}).state == State::UpToDate);
        CHECK(classify("machine_start_gcode", "M117 custom", current, {}).state == State::Custom);
    }
}

TEST_CASE("G-code sync: the owner's U1 copy merges onto main and onto PR #1273", "[GcodeSync]")
{
    const std::string copy = fixture("u1_copy_start_gcode.txt");
    const std::string base = fixture("u1_start_gcode_base.txt");
    const std::string added_line = "SET_VELOCITY_LIMIT SQUARE_CORNER_VELOCITY=3";
    const std::vector<std::string> history = { normalise(base) };

    for (const char *theirs_name : { "u1_start_gcode_main.txt", "u1_start_gcode_pr1273.txt" }) {
        DYNAMIC_SECTION("onto " << theirs_name) {
            const std::string theirs = fixture(theirs_name);
            std::vector<std::string> hist = history;
            hist.push_back(normalise(theirs));
            const FieldStatus st = classify("machine_start_gcode", copy, theirs, hist);
            REQUIRE(st.state == State::UpdateAvailable);
            CHECK(st.base == normalise(base));
            CHECK(st.similarity > 0.95);
            REQUIRE(st.clean);
            CHECK(st.user_lines == 1);
            // The result is the new parent text plus the owner's one line.
            CHECK(normalise(st.merged) == normalise(theirs) + "\n" + added_line);
            if (std::string(theirs_name).find("1273") != std::string::npos)
                CHECK(st.merged.find("bed_leveling_extruder") != std::string::npos);
        }
    }
}

TEST_CASE("G-code sync: the shipped Snapmaker history is current", "[GcodeSync]")
{
    History history;
    history.add_search_dir((source_resources() / "gcode_history").string());

    SECTION("the U1 0.4 history holds the base of the owner's copy") {
        const std::vector<std::string> texts = history.texts("Snapmaker", "Snapmaker U1 (0.4 nozzle)", "machine_start_gcode");
        REQUIRE(texts.size() > 2);
        CHECK(std::find(texts.begin(), texts.end(), normalise(fixture("u1_start_gcode_base.txt"))) != texts.end());
    }

    SECTION("the newest entry of every Snapmaker printer is the profile's text") {
        ScratchDir   scratch;
        DataDirGuard dd(scratch.root);
        const std::string profiles = (source_resources() / "profiles").string();
        PresetBundle      library;
        library.load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                              ForwardCompatibilitySubstitutionRule::EnableSilent);
        PresetBundle bundle;
        bundle.load_vendor_configs_from_json(profiles, "Snapmaker", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                             &library);
        size_t checked = 0;
        for (const Preset &printer : bundle.printers) {
            if (!printer.is_system)
                continue;
            for (const std::string &key : machine_gcode_keys()) {
                const std::vector<std::string> texts = history.texts("Snapmaker", printer.name, key);
                if (texts.empty() || !printer.config.has(key))
                    continue;
                INFO(printer.name << " / " << key
                                  << ": resources/gcode_history is out of date; run python scripts/gen_gcode_history.py");
                CHECK(texts.back() == normalise(printer.config.opt_string(key)));
                ++checked;
            }
        }
        CHECK(checked > 20);
    }
}

namespace {

const char *const VENDOR  = "GcodeSyncVendor";
const char *const PRINTER = "GS Printer 0.4 nozzle";

std::string lines(const std::string &tag, int n)
{
    std::string out;
    for (int i = 0; i < n; ++i)
        out += "G1 X" + std::to_string(i) + (i == 5 ? tag : std::string()) + "\n";
    return out;
}

// A vendor whose printer's start G-code moved from OLD to CURRENT, its history file, and three
// copies: one storing OLD unedited (with escaped newlines, as some profiles do), one storing OLD
// plus a line, one with a custom text.
struct SyncTree
{
    std::string old_text = lines("", 12) + "M117 old end\n";
    std::string current  = lines(" ; new", 12) + "M117 old end\n";
    std::string edited   = old_text + "M117 my line\n";
    std::string custom   = "M117 nothing alike\nG28\n";
    fs::path    datadir;

    explicit SyncTree(const fs::path &root) : datadir(root / "dd")
    {
        const fs::path sys = datadir / PRESET_SYSTEM_DIR;
        write_text(sys / (std::string(VENDOR) + ".json"), std::string(R"({
    "name": "GcodeSyncVendor", "version": "01.00.00.00", "force_update": "0", "description": "gcode sync test",
    "machine_model_list": [ { "name": "GS Printer", "sub_path": "machine/GS Printer.json" } ],
    "process_list": [], "filament_list": [],
    "machine_list": [ { "name": "fdm_gs_common", "sub_path": "machine/fdm_gs_common.json" },
                      { "name": ")") + PRINTER + R"(", "sub_path": "machine/)" + PRINTER + R"(.json" } ]
})");
        write_text(sys / VENDOR / "machine" / "GS Printer.json", R"({ "type": "machine_model", "name": "GS Printer", "model_id": "gs_printer",
    "nozzle_diameter": "0.4", "machine_tech": "FFF", "family": "GcodeSyncVendor", "bed_model": "", "bed_texture": "",
    "hotend_model": "", "default_materials": "" })");
        write_text(sys / VENDOR / "machine" / "fdm_gs_common.json",
                   R"({ "type": "machine", "name": "fdm_gs_common", "from": "system", "instantiation": "false", "nozzle_diameter": ["0.4"] })");
        write_text(sys / VENDOR / "machine" / (std::string(PRINTER) + ".json"),
                   std::string(R"({ "type": "machine", "name": ")") + PRINTER + R"(", "inherits": "fdm_gs_common", "from": "system",
    "setting_id": "GS_001", "instantiation": "true", "printer_model": "GS Printer", "printer_variant": "0.4",
    "machine_start_gcode": )" + json_str(current) + R"(, "machine_end_gcode": "M84\n" })");
        // The history the generator would write (plain JSON is read as well as .json.z).
        write_text(sys / "gcode_history" / (std::string(VENDOR) + ".json"),
                   std::string(R"({"format":1,"vendor":"GcodeSyncVendor","texts":[)") + json_str(normalise(old_text)) + "," +
                       json_str(normalise(current)) + "," + json_str("M84") + R"(],"printers":{")" + PRINTER +
                       R"(":{"machine_start_gcode":[0,1],"machine_end_gcode":[2]}}})");

        auto user = [&](const std::string &name, const std::string &gcode_json) {
            write_text(datadir / PRESET_USER_DIR / DEFAULT_USER_FOLDER_NAME / PRESET_PRINTER_NAME / (name + ".json"),
                       R"({"type":"machine","name":")" + name + R"(","from":"User","version":"01.00.00.00","inherits":")" + PRINTER +
                           R"(","machine_start_gcode":)" + gcode_json + "}");
        };
        // Escaped newlines inside the JSON string: decodes to the same text as OLD.
        std::string escaped = json_str(old_text);
        for (size_t p = escaped.find("\\n"); p != std::string::npos; p = escaped.find("\\n", p + 3))
            escaped.replace(p, 2, "\\\\n");
        user("Stale Copy", escaped);
        user("Edited Copy", json_str(edited));
        user("Custom Copy", json_str(custom));
    }

    fs::path user_file(const std::string &name) const
    {
        return datadir / PRESET_USER_DIR / DEFAULT_USER_FOLDER_NAME / PRESET_PRINTER_NAME / (name + ".json");
    }
};

const Preset &printer_named(const PresetBundle &bundle, const std::string &name)
{
    const Preset *p = bundle.printers.find_preset(name, false);
    REQUIRE(p != nullptr);
    return *p;
}

} // namespace

TEST_CASE("G-code sync: user printers at load", "[GcodeSync]")
{
    ScratchDir   scratch;
    SyncTree     tree(scratch.root);
    DataDirGuard dd(tree.datadir);
    History      history;
    history.add_search_dir((tree.datadir / PRESET_SYSTEM_DIR / "gcode_history").string());

    const std::string edited_file_before = read_text(tree.user_file("Edited Copy"));
    const std::string stale_file_before  = read_text(tree.user_file("Stale Copy"));
    REQUIRE(stale_file_before.find("\\\\n") != std::string::npos);

    PresetBundle bundle;
    bundle.gcode_history = &history;
    AppConfig app_config;

    SECTION("stale follows the parent silently; edited and custom stay as they are") {
        bundle.load_presets(app_config, ForwardCompatibilitySubstitutionRule::EnableSilent);
        const Preset &parent = printer_named(bundle, PRINTER);
        REQUIRE(parent.is_system);
        REQUIRE(normalise(parent.config.opt_string("machine_start_gcode")) == normalise(tree.current));

        const Preset &stale = printer_named(bundle, "Stale Copy");
        CHECK(stale.config.opt_string("machine_start_gcode") == parent.config.opt_string("machine_start_gcode"));
        const Preset &edited = printer_named(bundle, "Edited Copy");
        CHECK(edited.config.opt_string("machine_start_gcode") == tree.edited);
        const Preset &custom = printer_named(bundle, "Custom Copy");
        CHECK(custom.config.opt_string("machine_start_gcode") == tree.custom);

        REQUIRE(bundle.gcode_sync_events.size() == 1);
        CHECK(bundle.gcode_sync_events[0].printer == "Stale Copy");
        CHECK(bundle.gcode_sync_events[0].kind == LoadEvent::Kind::Followed);

        // Nothing was written by the load.
        CHECK(read_text(tree.user_file("Stale Copy")) == stale_file_before);
        CHECK(read_text(tree.user_file("Edited Copy")) == edited_file_before);

        // What the GUI shows for each copy.
        const auto edited_status = check_config(edited.config, parent, history);
        REQUIRE(edited_status.size() == 1);
        CHECK(edited_status[0].state == State::UpdateAvailable);
        CHECK(edited_status[0].clean);
        CHECK(edited_status[0].merged == tree.current + "M117 my line\n");
        const auto custom_status = check_config(custom.config, parent, history);
        REQUIRE(custom_status.size() == 1);
        CHECK(custom_status[0].state == State::Custom);
        CHECK(check_config(stale.config, parent, history).empty());

        // The next normal save of the stale copy drops the key: it follows the parent from now on.
        Preset stale_copy = stale;
        DynamicPrintConfig parent_config = parent.config;
        REQUIRE(stale_copy.save(&parent_config));
        const std::string saved = read_text(tree.user_file("Stale Copy"));
        CHECK(saved.find("machine_start_gcode") == std::string::npos);
        CHECK(saved.find(PRINTER) != std::string::npos);
    }

    SECTION("with the preference on, a clean merge is applied in memory, the file untouched") {
        app_config.set("gcode_sync_auto_apply", "true");
        bundle.load_presets(app_config, ForwardCompatibilitySubstitutionRule::EnableSilent);
        const Preset &edited = printer_named(bundle, "Edited Copy");
        CHECK(edited.config.opt_string("machine_start_gcode") == tree.current + "M117 my line\n");
        CHECK(printer_named(bundle, "Custom Copy").config.opt_string("machine_start_gcode") == tree.custom);
        CHECK(bundle.gcode_sync_events.size() == 2);
        CHECK(read_text(tree.user_file("Edited Copy")) == edited_file_before);
    }

    SECTION("with the preference on, a field the user chose to keep is not merged") {
        app_config.set("gcode_sync_auto_apply", "true");
        app_config.set("gcode_sync", "Edited Copy|machine_start_gcode", "keep:" + text_hash(tree.current));
        bundle.load_presets(app_config, ForwardCompatibilitySubstitutionRule::EnableSilent);
        CHECK(printer_named(bundle, "Edited Copy").config.opt_string("machine_start_gcode") == tree.edited);
        REQUIRE(bundle.gcode_sync_events.size() == 1);
        CHECK(bundle.gcode_sync_events[0].printer == "Stale Copy");
    }

    SECTION("a keep for an older system text does not hold back a newer one") {
        app_config.set("gcode_sync_auto_apply", "true");
        app_config.set("gcode_sync", "Edited Copy|machine_start_gcode", "keep:" + text_hash(tree.old_text));
        bundle.load_presets(app_config, ForwardCompatibilitySubstitutionRule::EnableSilent);
        CHECK(printer_named(bundle, "Edited Copy").config.opt_string("machine_start_gcode") == tree.current + "M117 my line\n");
    }
}

TEST_CASE("G-code sync: system printers and their G-code are never touched", "[GcodeSync]")
{
    ScratchDir   scratch;
    SyncTree     tree(scratch.root);
    DataDirGuard dd(tree.datadir);
    History      history;
    history.add_search_dir((tree.datadir / PRESET_SYSTEM_DIR / "gcode_history").string());

    PresetBundle bundle;
    bundle.gcode_history = &history;
    AppConfig app_config;
    app_config.set("gcode_sync_auto_apply", "true");
    bundle.load_presets(app_config, ForwardCompatibilitySubstitutionRule::EnableSilent);

    const Preset &parent = printer_named(bundle, PRINTER);
    CHECK(parent.config.opt_string("machine_start_gcode") == tree.current);
    CHECK(parent.config.opt_string("machine_end_gcode") == "M84\n");
    for (const LoadEvent &ev : bundle.gcode_sync_events)
        CHECK(ev.printer != PRINTER);
    // A system preset checked against itself has nothing to report.
    CHECK(check_config(parent.config, parent, history).empty());
}

TEST_CASE("G-code sync: highlight ranges and scroll map for the compare view", "[GcodeSync]")
{
    using H = Highlight;

    SECTION("lines two texts do not share") {
        const DiffRanges r = diff_ranges("A\nB\nC\nD\nE", "A\nX\nC\nD\nE\nF\nG", H::Yours, H::System);
        CHECK(r.a == std::vector<LineRange>{ { 1, 2, H::Yours } });
        CHECK(r.b == (std::vector<LineRange>{ { 1, 2, H::System }, { 5, 7, H::System } }));
        CHECK(diff_ranges("A\nB", "A\nB", H::Yours, H::System).a.empty());
        CHECK(diff_ranges("", "A\nB", H::Yours, H::System).b == std::vector<LineRange>{ { 0, 2, H::System } });
    }

    SECTION("a clean merge: the user's lines and Edge's lines") {
        const Diff3Result r = diff3("L1\nL2\nL3\nL4\nL5", "L1\nUSER\nL3\nL4\nL5", "L1\nL2\nL3\nL4\nEDGE\nEDGE2");
        REQUIRE(r.clean);
        REQUIRE(r.origin.size() == split_lines(r.merged).size());
        CHECK(merged_ranges(r) == (std::vector<LineRange>{ { 1, 2, H::Yours }, { 4, 6, H::System } }));
    }

    SECTION("a conflict block, markers included") {
        const Diff3Result r = diff3("L1\nL2\nL3", "L1\nUSER\nL3", "L1\nEDGE\nL3");
        REQUIRE_FALSE(r.clean);
        REQUIRE(r.origin.size() == split_lines(r.merged).size());
        // L1, <<<<<<<, USER, =======, EDGE, >>>>>>>, L3
        CHECK(merged_ranges(r) == std::vector<LineRange>{ { 1, 6, H::Conflict } });
        CHECK(r.origin[2] == Origin::ConflictOurs);
        CHECK(r.origin[4] == Origin::ConflictTheirs);
    }

    SECTION("the same change on both sides counts as Edge's") {
        const Diff3Result r = diff3("A\nB", "A\nC", "A\nC");
        CHECK(merged_ranges(r) == std::vector<LineRange>{ { 1, 2, H::System } });
    }

    SECTION("scrolling map: matched lines line up, changed lines follow the last match") {
        CHECK(line_map("A\nB\nC\nD", "A\nX\nY\nZ\nC\nD") == std::vector<size_t>{ 0, 1, 4, 5 });
        CHECK(line_map("A\nB\nC\nD\nE", "A\nE") == std::vector<size_t>{ 0, 1, 1, 1, 1 });
        CHECK(line_map("A\nB", "") == std::vector<size_t>{ 0, 0 });
        CHECK(line_map("", "A").empty());
    }
}

// ------------------------------------------------------------------------------------------------
// PR 2

TEST_CASE("G-code sync: required placeholders table", "[GcodeSync][RequiredPlaceholders]")
{
    using namespace RequiredPlaceholders;
    auto config = [](std::initializer_list<ConfigBase::SetDeserializeItem> items) {
        DynamicPrintConfig c = DynamicPrintConfig::full_print_config();
        c.set_deserialize_strict(items);
        return c;
    };
    auto names = [](const std::vector<const Rule *> &rules) {
        std::vector<std::string> out;
        for (const Rule *r : rules)
            out.emplace_back(r->placeholder);
        return out;
    };

    SECTION("every row names real settings and a machine G-code field, with its own warning id") {
        std::set<int> ids;
        for (const Rule &r : rules()) {
            INFO(r.setting);
            CHECK(print_config_def.get(r.setting) != nullptr);
            CHECK(print_config_def.get(r.gcode_key) != nullptr);
            CHECK(std::find(machine_gcode_keys().begin(), machine_gcode_keys().end(), r.gcode_key) != machine_gcode_keys().end());
            CHECK(ids.insert(r.warning_id).second);
            CHECK(rule_for_warning_id(r.warning_id) == &r);
        }
        CHECK(rules().size() == 2);
        CHECK(rule_for_warning_id(int(PrintStateBase::SlicingDefaultNotification)) == nullptr);
        CHECK(rule_for_warning_id(int(PrintStateBase::SlicingBedLevelingTool)) == nullptr);
    }
    SECTION("defaults ask for nothing") {
        CHECK(missing(config({ { "machine_start_gcode", "G28" }, { "change_filament_gcode", "T[next_extruder]" } }), true).empty());
    }
    SECTION("bed leveling tool: a tool picked needs bed_leveling_extruder in the start G-code") {
        const auto miss = missing(config({ { "bed_leveling_tool", "2" }, { "machine_start_gcode", "G28\nT{initial_extruder}" } }), false);
        REQUIRE(miss.size() == 1);
        CHECK(std::string(miss[0]->placeholder) == "bed_leveling_extruder");
        CHECK(std::string(miss[0]->gcode_key) == "machine_start_gcode");
        CHECK(miss[0]->warning_id == int(PrintStateBase::SlicingBedLevelingToolIgnored));
        CHECK(miss[0]->own_prompt);
        CHECK(missing(config({ { "bed_leveling_tool", "2" }, { "machine_start_gcode", "T{bed_leveling_extruder}" } }), false).empty());
        CHECK(missing(config({ { "bed_leveling_tool", "0" }, { "machine_start_gcode", "G28" } }), false).empty());
    }
    SECTION("wipe tower Type 1 needs flush_length in the change filament G-code, only with a tower") {
        const DynamicPrintConfig without = config({ { "wipe_tower_type", "type1" }, { "change_filament_gcode", "T[next_extruder]" } });
        CHECK(names(missing(without, true)) == std::vector<std::string>{ "flush_length" });
        CHECK(missing(without, false).empty());
        CHECK(missing(config({ { "wipe_tower_type", "type1" }, { "change_filament_gcode", "G1 E{flush_length_1}\nT[next_extruder]" } }), true)
                  .empty());
        CHECK(missing(config({ { "wipe_tower_type", "type2" }, { "change_filament_gcode", "T[next_extruder]" } }), true).empty());
        const Rule *r = rule_for_warning_id(int(PrintStateBase::SlicingTowerType1NoFlushLength));
        REQUIRE(r != nullptr);
        CHECK_FALSE(r->own_prompt);
    }
    SECTION("both rows at once: one entry each") {
        CHECK(names(missing(config({ { "bed_leveling_tool", "1" }, { "machine_start_gcode", "G28" }, { "wipe_tower_type", "type1" },
                                     { "change_filament_gcode", "T[next_extruder]" } }),
                            true)) == std::vector<std::string>{ "bed_leveling_extruder", "flush_length" });
    }
    SECTION("a config without the setting or the field misses nothing") {
        DynamicPrintConfig c;
        c.set_key_value("machine_start_gcode", new ConfigOptionString("G28"));
        CHECK(missing(c, true).empty());
    }
}

TEST_CASE("G-code sync: a recorded base is the merge base", "[GcodeSync]")
{
    // W -> X changed line 2, X -> Y changed line 8. The user's copy was made from X and put line 2 back
    // as W had it, plus a line: closest to W, but based on X.
    auto text = [](const char *l2, const char *l8) {
        std::string out;
        for (int i = 0; i < 12; ++i)
            out += "G1 X" + std::to_string(i) + (i == 2 ? l2 : i == 8 ? l8 : "") + "\n";
        return out;
    };
    const std::string w = text(" ; w", ""), x = text(" ; x", ""), y = text(" ; x", " ; y");
    const std::vector<std::string> history = { normalise(w), normalise(x), normalise(y) };
    const std::string user = w + "M117 mine\n";

    SECTION("without a hash the closest text (W) is the base: Edge's line 2 comes back") {
        const FieldStatus st = classify("machine_start_gcode", user, y, history);
        REQUIRE(st.state == State::UpdateAvailable);
        CHECK(st.base == normalise(w));
        CHECK(st.merged == y + "M117 mine\n");
    }
    SECTION("with X recorded, the user's line 2 stays and only line 8 is merged") {
        const FieldStatus st = classify("machine_start_gcode", user, y, history, text_hash(x));
        REQUIRE(st.state == State::UpdateAvailable);
        REQUIRE(st.clean);
        CHECK(st.base == normalise(x));
        CHECK(st.merged == text(" ; w", " ; y") + "M117 mine\n");
    }
    SECTION("the current text recorded: up to date") {
        CHECK(classify("machine_start_gcode", y + "M117 mine\n", y, history, text_hash(y)).state == State::UpToDate);
    }
    SECTION("a hash the history does not hold falls back to the closest text") {
        const FieldStatus st = classify("machine_start_gcode", user, y, history, "0123456789abcdef");
        REQUIRE(st.state == State::UpdateAvailable);
        CHECK(st.base == normalise(w));
    }
    SECTION("a recorded base the text no longer resembles: custom") {
        CHECK(classify("machine_start_gcode", "M117 custom\nG28\n", y, history, text_hash(x)).state == State::Custom);
    }
}

namespace {

fs::path info_file(const fs::path &json) { return fs::path(json).replace_extension(".info"); }

std::string info_line(const std::string &key, const std::string &hash) { return "gcode_base_" + key + " = " + hash; }

// Save the edited printer preset as `name`, the way Tab::save_preset does.
void save_printer(PresetBundle &bundle, const std::string &name, const std::string &start_gcode)
{
    bundle.printers.get_edited_preset().config.set_key_value("machine_start_gcode", new ConfigOptionString(start_gcode));
    bundle.printers.save_current_preset(name);
}

} // namespace

TEST_CASE("G-code sync: the base hash in a printer's .info", "[GcodeSync]")
{
    ScratchDir   scratch;
    SyncTree     tree(scratch.root);
    DataDirGuard dd(tree.datadir);
    History      history;
    history.add_search_dir((tree.datadir / PRESET_SYSTEM_DIR / "gcode_history").string());
    AppConfig app_config;
    const std::string key = "machine_start_gcode";

    auto load = [&](PresetBundle &bundle) {
        bundle.gcode_history = &history;
        bundle.load_presets(app_config, ForwardCompatibilitySubstitutionRule::EnableSilent);
    };
    auto status = [&](const PresetBundle &bundle, const std::string &name) {
        const Preset &p      = printer_named(bundle, name);
        const auto    fields = check_config(p.config, printer_named(bundle, PRINTER), history, &p.gcode_bases);
        REQUIRE(fields.size() == 1);
        return fields[0];
    };

    SECTION("a field edited from the system printer records the system text it started from") {
        {
            PresetBundle bundle;
            load(bundle);
            REQUIRE(bundle.printers.select_preset_by_name(PRINTER, true));
            save_printer(bundle, "New Copy", tree.current + "M117 my line\n");
            CHECK(printer_named(bundle, "New Copy").gcode_bases.at(key) == text_hash(tree.current));
            // The end G-code was not edited: not stored, no entry.
            CHECK(printer_named(bundle, "New Copy").gcode_bases.count("machine_end_gcode") == 0);
        }
        const std::string info = read_text(info_file(tree.user_file("New Copy")));
        CHECK(info.find(info_line(key, text_hash(tree.current))) != std::string::npos);
        CHECK(info.find("updated_time") != std::string::npos); // the usual lines are still there

        PresetBundle again;
        load(again);
        CHECK(printer_named(again, "New Copy").gcode_bases.at(key) == text_hash(tree.current));
        CHECK(status(again, "New Copy").state == State::UpToDate);
    }
    SECTION("a copy from before PR 2 (no hash, an old-style .info) keeps its update, and saving it records no guess") {
        write_text(info_file(tree.user_file("Edited Copy")), "sync_info = \nuser_id = \nsetting_id = \nbase_id = \nupdated_time = 1700000000\n");
        {
            PresetBundle bundle;
            load(bundle);
            CHECK(printer_named(bundle, "Edited Copy").gcode_bases.empty());
            CHECK(status(bundle, "Edited Copy").state == State::UpdateAvailable);
            REQUIRE(bundle.printers.select_preset_by_name("Edited Copy", true));
            save_printer(bundle, "Edited Copy", tree.edited + "M117 second line\n");
        }
        CHECK(read_text(info_file(tree.user_file("Edited Copy"))).find("gcode_base_") == std::string::npos);
        PresetBundle again;
        load(again);
        CHECK(status(again, "Edited Copy").state == State::UpdateAvailable);
    }
    SECTION("a recorded base stays until the update is in the text, then moves to the current text") {
        write_text(info_file(tree.user_file("Edited Copy")),
                   "sync_info = \nuser_id = \nsetting_id = \nbase_id = \nupdated_time = 1700000000\n" + info_line(key, text_hash(tree.old_text)) + "\n");
        std::string merged;
        {
            PresetBundle bundle;
            load(bundle);
            CHECK(printer_named(bundle, "Edited Copy").gcode_bases.at(key) == text_hash(tree.old_text));
            const FieldStatus st = status(bundle, "Edited Copy");
            REQUIRE(st.state == State::UpdateAvailable);
            REQUIRE(st.clean);
            merged = st.merged;
            // Another edit, update not applied: the base stays.
            REQUIRE(bundle.printers.select_preset_by_name("Edited Copy", true));
            save_printer(bundle, "Edited Copy", tree.edited + "M117 second line\n");
            CHECK(printer_named(bundle, "Edited Copy").gcode_bases.at(key) == text_hash(tree.old_text));
        }
        CHECK(read_text(info_file(tree.user_file("Edited Copy"))).find(info_line(key, text_hash(tree.old_text))) != std::string::npos);
        {
            // Review update > Apply, then Save.
            PresetBundle bundle;
            load(bundle);
            REQUIRE(bundle.printers.select_preset_by_name("Edited Copy", true));
            save_printer(bundle, "Edited Copy", merged);
            CHECK(printer_named(bundle, "Edited Copy").gcode_bases.at(key) == text_hash(tree.current));
        }
        PresetBundle again;
        load(again);
        CHECK(status(again, "Edited Copy").state == State::UpToDate);
    }
    SECTION("reset to the system text: the key and its base are dropped") {
        write_text(info_file(tree.user_file("Edited Copy")),
                   "updated_time = 1700000000\n" + info_line(key, text_hash(tree.old_text)) + "\n");
        PresetBundle bundle;
        load(bundle);
        REQUIRE(bundle.printers.select_preset_by_name("Edited Copy", true));
        save_printer(bundle, "Edited Copy", printer_named(bundle, PRINTER).config.opt_string(key));
        CHECK(printer_named(bundle, "Edited Copy").gcode_bases.empty());
        CHECK(read_text(info_file(tree.user_file("Edited Copy"))).find("gcode_base_") == std::string::npos);
        CHECK(read_text(tree.user_file("Edited Copy")).find(key) == std::string::npos);
    }
    SECTION("a custom text records nothing") {
        PresetBundle bundle;
        load(bundle);
        REQUIRE(bundle.printers.select_preset_by_name(PRINTER, true));
        save_printer(bundle, "Custom New", "M117 nothing alike\nG28\n");
        CHECK(printer_named(bundle, "Custom New").gcode_bases.empty());
    }
}

namespace {

const std::string X1C      = "Bambu Lab X1 Carbon 0.4 nozzle";
const std::string X1C_PROC = "0.20mm Standard @BBL X1C";
const std::string X1C_PLA  = "Bambu PLA Basic @BBL X1C";

// A bundle with the shipped BBL system presets (no user presets), the data dir in `datadir`.
std::unique_ptr<PresetBundle> bbl_bundle(const fs::path &datadir)
{
    DataDirGuard      dd(datadir);
    const std::string profiles = (source_resources() / "profiles").string();
    static std::unique_ptr<PresetBundle> library; // the filament library, loaded once
    if (!library) {
        library = std::make_unique<PresetBundle>();
        library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
    }
    auto bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, "BBL", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    return bundle;
}

void select_x1c(PresetBundle &bundle)
{
    REQUIRE(bundle.printers.select_preset_by_name(X1C, true));
    bundle.update_compatible(PresetSelectCompatibleType::Always);
    REQUIRE(bundle.prints.select_preset_by_name(X1C_PROC, true));
    REQUIRE(bundle.filaments.select_preset_by_name(X1C_PLA, true));
    bundle.set_num_filaments(1, std::vector<std::string>{ "#E01919" });
    bundle.filament_presets = { X1C_PLA };
    bundle.update_compatible(PresetSelectCompatibleType::Never);
}

// Plater::export_3mf of a cube with the bundle's settings.
void store_project(PresetBundle &bundle, const std::string &path)
{
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "cube";
    object->add_volume(make_cube(20., 20., 20.))->name = "cube";
    object->add_instance()->set_offset({ 100., 100., 0. });
    object->ensure_on_bed();
    PlateData *plate   = new PlateData();
    plate->plate_index = 0;
    plate->objects_and_instances.emplace_back(0, 0);
    DynamicPrintConfig cfg = bundle.full_config_secure();
    StoreParams        sp;
    sp.path            = path.c_str();
    sp.model           = &model;
    sp.config          = &cfg;
    sp.plate_data_list = { plate };
    sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    const bool ok      = store_bbs_3mf(sp);
    release_PlateData_list(sp.plate_data_list);
    REQUIRE(ok);
}

// Plater::priv::load_files for a project's config.
void open_project(PresetBundle &bundle, const std::string &path)
{
    Model                     model;
    DynamicPrintConfig        loaded;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plates;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence;
    REQUIRE(load_bbs_3mf(path.c_str(), &loaded, &ctxt, &model, &plates, &project_presets, &is_bbl_3mf, &file_version, nullptr, strategy));
    release_PlateData_list(plates);
    for (Preset *p : project_presets)
        delete p;
    DynamicPrintConfig config;
    config.apply(static_cast<const ConfigBase &>(FullPrintConfig::defaults()));
    config += std::move(loaded);
    Preset::normalize(config);
    bundle.load_config_model(path, std::move(config), file_version);
}

} // namespace

TEST_CASE("G-code sync: a 3MF project's printer G-code against the shipped texts", "[GcodeSync][3MF]")
{
    ScratchDir scratch;
    fs::create_directories(scratch.root / "dd");
    History history;
    history.add_search_dir((source_resources() / "gcode_history").string());
    const std::string key = "machine_start_gcode";
    const std::vector<std::string> shipped = history.texts("BBL", X1C, key);
    REQUIRE(shipped.size() >= 2);
    const std::string old_text = shipped.front();

    // Session 1 stores a project whose X1C start G-code is `start` (an edit of the system printer), session 2 opens it.
    auto round_trip = [&](const std::string &start) {
        const std::string path = (scratch.root / "project.3mf").string();
        {
            auto bundle = bbl_bundle(scratch.root / "dd");
            select_x1c(*bundle);
            REQUIRE(normalise(bundle->printers.get_selected_preset().config.opt_string(key)) != normalise(old_text));
            bundle->printers.get_edited_preset().config.set_key_value(key, new ConfigOptionString(start));
            bundle->printers.update_dirty();
            store_project(*bundle, path);
        }
        auto bundle = bbl_bundle(scratch.root / "dd");
        select_x1c(*bundle);
        open_project(*bundle, path);
        REQUIRE(bundle->printers.get_selected_preset().name == X1C);
        CHECK(normalise(bundle->printers.get_edited_preset().config.opt_string(key)) == normalise(start));
        const auto fields = check_loaded_project(bundle->printers, history);
        // Warning only: the project's G-code is as it was.
        CHECK(normalise(bundle->printers.get_edited_preset().config.opt_string(key)) == normalise(start));
        return fields;
    };

    SECTION("an earlier system text") {
        const auto fields = round_trip(old_text + "\n");
        REQUIRE(fields.size() == 1);
        CHECK(fields[0].key == key);
        CHECK(fields[0].state == State::Stale);
    }
    SECTION("an edit of an earlier system text") {
        const auto fields = round_trip(old_text + "\nM117 mine\n");
        REQUIRE(fields.size() == 1);
        CHECK(fields[0].state == State::UpdateAvailable);
        CHECK(fields[0].base == old_text);
    }
    SECTION("an edit of the current text: nothing to say") {
        auto bundle = bbl_bundle(scratch.root / "dd");
        const std::string current = bundle->printers.find_preset(X1C, false)->config.opt_string(key);
        CHECK(round_trip(current + "M117 mine\n").empty());
    }
    SECTION("an old text the project does not list as changed follows the system printer: nothing to say") {
        auto bundle = bbl_bundle(scratch.root / "dd");
        select_x1c(*bundle);
        DynamicPrintConfig config = bundle->full_config_secure(); // nothing changed: the printer lists no G-code key
        config.set_key_value(key, new ConfigOptionString(old_text));
        Preset::normalize(config);
        auto opened = bbl_bundle(scratch.root / "dd");
        select_x1c(*opened);
        opened->load_config_model((scratch.root / "old.3mf").string(), std::move(config));
        CHECK(normalise(opened->printers.get_edited_preset().config.opt_string(key)) ==
              normalise(opened->printers.find_preset(X1C, false)->config.opt_string(key)));
        CHECK(check_loaded_project(opened->printers, history).empty());
    }
}
