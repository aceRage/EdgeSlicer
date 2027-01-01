// The Custom settings view: its layout file (custom_view.json) and which lines it shows. See
// src/libslic3r/CustomView.hpp and SettingsView.hpp.
#include <catch2/catch.hpp>

#include "libslic3r/CustomView.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/SettingsView.hpp"
#include "libslic3r/Utils.hpp"

#include <nlohmann/json.hpp>

#include <boost/filesystem.hpp>

#include <set>
#include <string>
#include <vector>

using namespace Slic3r;
using nlohmann::json;
namespace fs = boost::filesystem;

namespace {

// Simple and on Bambu's list; Advanced and on it; Advanced and EdgeSlicer's own (test_settings_view.cpp pins these).
const char *simple_key   = "wall_loops";
const char *advanced_key = "wall_sequence";
const char *own_key      = "staggered_inner_seams";

struct ScratchDir
{
    fs::path path = fs::temp_directory_path() / fs::unique_path("edge_custom_view_%%%%-%%%%");
    ScratchDir() { fs::create_directories(path); }
    ~ScratchDir()
    {
        boost::system::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string file() const { return (path / "custom_view.json").string(); }
    void        write(const std::string &text) const { save_string_file(file(), text); }
    std::string read() const
    {
        std::string text;
        load_string_file(file(), text);
        return text;
    }
};

ViewFilter custom(const CustomViewSets &sets, ViewChoice base = ViewChoice::Advanced)
{
    ViewFilter f;
    f.level  = effective_level(base, false);
    f.view   = base == ViewChoice::Bambu ? SettingsView::Bambu : SettingsView::Default;
    f.custom = &sets;
    return f;
}

LineShow show(const ViewFilter &f, const std::string &key, const std::string &row = std::string())
{
    return line_show(f, { key }, print_config_def.get(key)->mode, row);
}

} // namespace

TEST_CASE("Custom view: the app config values", "[CustomView]")
{
    CHECK(settings_view_from_string("custom") == SettingsView::Custom);
    CHECK(settings_view_to_string(SettingsView::Custom) == "custom");
    CHECK(view_choice("simple", "custom") == ViewChoice::Custom);
    CHECK(view_choice("advanced", "custom") == ViewChoice::Custom);
    // An EdgeSlicer without this view reads any other settings_view as none and shows the level: the base's.
    CHECK(view_choice_config(ViewChoice::Custom, ViewChoice::Basic).user_mode == "simple");
    CHECK(view_choice_config(ViewChoice::Custom, ViewChoice::Advanced).user_mode == "advanced");
    CHECK(view_choice_config(ViewChoice::Custom, ViewChoice::Bambu).user_mode == "advanced");
    CHECK(view_choice_config(ViewChoice::Custom, ViewChoice::Basic).settings_view == "custom");
    CHECK(effective_level(ViewChoice::Custom, false, ViewChoice::Basic) == comSimple);
    CHECK(effective_level(ViewChoice::Custom, true, ViewChoice::Basic) == comSimple);
    CHECK(effective_level(ViewChoice::Custom, false, ViewChoice::Bambu) == comAdvanced);
    CHECK(effective_level(ViewChoice::Custom, true, ViewChoice::Advanced) == comDevelop);
}

TEST_CASE("Custom view: nothing hidden shows what the base shows", "[CustomView]")
{
    const CustomViewSets        none;
    const std::set<std::string> changed{ own_key };
    for (const ViewChoice base : { ViewChoice::Basic, ViewChoice::Advanced, ViewChoice::Bambu }) {
        ViewFilter with = custom(none, base);
        with.changed    = &changed;
        with.unsaved    = &changed;
        ViewFilter without = with;
        without.custom     = nullptr;
        size_t different = 0;
        for (const auto &[key, def] : print_config_def.options)
            if (line_show(with, { key }, def.mode) != line_show(without, { key }, def.mode))
                ++different;
        INFO("base " << int(base));
        CHECK(different == 0);
        for (const ConfigOptionMode mode : { comSimple, comAdvanced, comDevelop })
            for (const bool any : { false, true })
                CHECK(widget_line_show(with, any, mode) == widget_line_show(without, any, mode));
    }
}

TEST_CASE("Custom view: an unsaved value changes nothing in the other views", "[CustomView]")
{
    const std::set<std::string> unsaved{ own_key };
    ViewFilter                  bambu;
    bambu.level   = comAdvanced;
    bambu.view    = SettingsView::Bambu;
    bambu.unsaved = &unsaved;
    CHECK(show(bambu, own_key) == LineShow::Hidden);
}

TEST_CASE("Custom view: a hidden setting", "[CustomView]")
{
    CustomViewSets sets;
    sets.hide_key(simple_key);
    ViewFilter                  f = custom(sets);
    const std::set<std::string> just_it{ simple_key };

    CHECK(show(f, simple_key) == LineShow::Hidden);
    CHECK(line_hidden_by_user(f, { simple_key }, comSimple));
    CHECK(show(f, advanced_key) == LineShow::Shown);
    CHECK_FALSE(line_hidden_by_user(f, { advanced_key }, comAdvanced));

    SECTION("comes back while it is changed")
    {
        f.changed = &just_it;
        CHECK(show(f, simple_key) == LineShow::ShownHiddenChanged);
        CHECK_FALSE(line_hidden_by_user(f, { simple_key }, comSimple));
    }
    SECTION("comes back while it is not saved")
    {
        f.unsaved = &just_it;
        CHECK(show(f, simple_key) == LineShow::ShownHiddenUnsaved);
    }
    SECTION("comes back when it is opened")
    {
        f.revealed = &just_it;
        CHECK(show(f, simple_key) == LineShow::ShownHiddenRevealed);
    }
    SECTION("a line with several settings comes back with any of them")
    {
        const std::set<std::string> second{ advanced_key };
        f.changed = &second;
        CHECK(line_show(f, { std::string(simple_key) + "#0", advanced_key }, comSimple) == LineShow::ShownHiddenChanged);
        f.changed = nullptr;
        CHECK(line_show(f, { std::string(simple_key) + "#0", advanced_key }, comSimple) == LineShow::Hidden);
        // Hidden by its first setting only ...
        CHECK(line_show(f, { advanced_key, simple_key }, comAdvanced) == LineShow::Shown);
        // ... or by the row's key, where an object tab dropped the first one.
        CHECK(show(f, advanced_key, simple_key) == LineShow::Hidden);
    }
}

TEST_CASE("Custom view: what the base hides follows the base", "[CustomView]")
{
    CustomViewSets sets;
    sets.hide_key(advanced_key);
    const std::set<std::string> keys{ advanced_key };
    ViewFilter                  f = custom(sets, ViewChoice::Basic);
    f.changed = &keys;
    f.unsaved = &keys;
    // As in Basic: changed or not, an Advanced line does not show, and it does not count as hidden by the user.
    CHECK(show(f, advanced_key) == LineShow::Hidden);
    CHECK_FALSE(line_hidden_by_user(f, { advanced_key }, comAdvanced));
    // A message about it still finds it.
    f.revealed = &keys;
    CHECK(show(f, advanced_key) == LineShow::ShownHiddenRevealed);
    const CustomViewSets none;
    f.custom = &none;
    CHECK(show(f, advanced_key) == LineShow::Shown);
    f.revealed = nullptr;
    CHECK(show(f, advanced_key) == LineShow::Hidden);
}

TEST_CASE("Custom view: a ticked setting shows whatever the base", "[CustomView]")
{
    CustomViewSets sets;
    sets.show_key(own_key, false);
    CHECK(show(custom(sets, ViewChoice::Basic), own_key) == LineShow::Shown);
    CHECK(show(custom(sets, ViewChoice::Bambu), own_key) == LineShow::Shown);
    // Not a Developer line without Developer mode.
    std::string developer;
    for (const auto &[key, def] : print_config_def.options)
        if (def.mode == comDevelop && developer.empty())
            developer = key;
    REQUIRE_FALSE(developer.empty());
    sets.show_key(developer, false);
    CHECK(show(custom(sets), developer) == LineShow::Hidden);

    // Hiding it again takes the tick away.
    sets.hide_key(own_key);
    CHECK(sets.shown_keys.count(own_key) == 0);
    CHECK(show(custom(sets, ViewChoice::Basic), own_key) == LineShow::Hidden);
    sets.show_key(own_key, true);
    CHECK(sets.shown_keys.count(own_key) == 0);
    CHECK(sets.hidden_keys.empty());
}

TEST_CASE("Custom view: a hidden section or page", "[CustomView]")
{
    CustomViewSets sets;
    sets.show_key(own_key, false);
    ViewFilter f       = custom(sets);
    f.container_hidden = true;
    const std::vector<std::vector<std::string>> lines{ { simple_key }, { advanced_key } };
    const std::vector<ConfigOptionMode>         modes{ comSimple, comAdvanced };

    CHECK_FALSE(group_visible(f, modes, lines));
    CHECK(show(f, own_key) == LineShow::Hidden); // a tick does not pull a line out of it
    CHECK(widget_line_show(f, false, comSimple, true) == LineShow::Hidden);
    // A section of rows without settings goes too.
    CHECK_FALSE(group_visible(f, {}, {}));
    f.container_hidden = false;
    CHECK(group_visible(f, {}, {}));
    f.container_hidden = true;

    const std::set<std::string> one{ advanced_key };
    f.changed = &one;
    CHECK(group_visible(f, modes, lines));
    CHECK(show(f, simple_key) == LineShow::Hidden);
    CHECK(show(f, advanced_key) == LineShow::ShownHiddenChanged);
    // It comes back with that line only, and whole once all of it is shown again.
    CHECK(widget_line_show(f, true, comSimple, true) == LineShow::Hidden);
    CHECK(widget_line_show(f, true, comSimple, false) == LineShow::Shown);
}

TEST_CASE("Custom view: a button goes with the last setting of its section", "[CustomView]")
{
    const CustomViewSets sets;
    const ViewFilter     f = custom(sets);
    CHECK(widget_line_show(f, true, comSimple, true) == LineShow::Shown);
    CHECK(widget_line_show(f, false, comSimple, true) == LineShow::Hidden);
    // A section of buttons only, and one whose settings the printer hides, stay as they are.
    CHECK(widget_line_show(f, false, comSimple, false) == LineShow::Shown);
}

namespace {
using Keys = std::vector<std::string>;
// The settings without a section.
Keys loose(const FrequentPage &page) { return page.empty() ? Keys() : page.front().keys; }
CustomViewLayout frequent_file(const std::string &list, const std::string &sections)
{
    const CustomViewFile::Content content = CustomViewFile::parse(R"({ "layouts": { "default": { "process": { "hidden_pages": ["Others"], "frequent": )" +
                                                                  list + R"(, "frequent_sections": )" + sections + " } } } }");
    REQUIRE(content.ok);
    REQUIRE(content.layout.process.page_hidden("Others"));
    return content.layout;
}
Keys frequent_in(const std::string &list)
{
    const CustomViewSets sets = frequent_file(list, "null").process;
    const FrequentPage   page = frequent_page_rows(&sets, false);
    CHECK(page.size() <= 1);
    return loose(page);
}
} // namespace

TEST_CASE("Frequent page: the default list", "[CustomView]")
{
    const Keys           four{ "layer_height", "sparse_infill_density", "wall_loops", "enable_support" };
    const CustomViewSets untouched;
    for (const std::string &key : four)
        CHECK(print_config_def.has(key));
    // The other views, and the Custom one until the user changes it: on objects and parts only.
    CHECK(loose(frequent_page_rows(nullptr, true)) == four);
    CHECK(frequent_page_rows(nullptr, false).empty());
    CHECK(loose(frequent_page_rows(&untouched, true)) == four);
    CHECK(frequent_page_rows(&untouched, false).empty());
}

TEST_CASE("Frequent page: add, remove and order", "[CustomView]")
{
    CustomViewSets sets;
    sets.set_frequent("wall_loops", true); // it is there
    CHECK_FALSE(sets.frequent);
    sets.set_frequent("seam_gap", false); // it is not
    CHECK_FALSE(sets.frequent);

    sets.set_frequent("seam_gap", true);
    CHECK(sets.on_frequent("seam_gap"));
    CHECK(loose(frequent_page_rows(&sets, false)) == Keys{ "layer_height", "sparse_infill_density", "wall_loops", "enable_support", "seam_gap" });
    CHECK(frequent_page_rows(&sets, true) == frequent_page_rows(&sets, false));
    CHECK(frequent_page_rows(nullptr, false).empty());
    CHECK(sets.empty()); // nothing is hidden by it

    sets.set_frequent("layer_height", false);
    sets.swap_frequent("seam_gap", "wall_loops");
    CHECK(loose(sets.frequent_list()) == Keys{ "sparse_infill_density", "seam_gap", "enable_support", "wall_loops" });
    const CustomViewSets before = sets;
    sets.swap_frequent("seam_gap", "layer_height");
    CHECK(sets == before);

    for (const std::string &key : loose(sets.frequent_list()))
        sets.set_frequent(key, false);
    CHECK(frequent_page_rows(&sets, true) == FrequentPage(1));
    sets.frequent.reset();
    CHECK(sets == CustomViewSets());
}

TEST_CASE("Frequent page: what hides a setting on its own page does not count", "[CustomView]")
{
    CustomViewSets sets;
    sets.hide_key(simple_key);
    ViewFilter f = custom(sets, ViewChoice::Basic);
    f.picked     = true;
    CHECK(show(f, simple_key) == LineShow::Shown);
    CHECK_FALSE(line_hidden_by_user(f, { simple_key }, comSimple));
    CHECK(show(f, advanced_key) == LineShow::Shown); // Basic hides it
    CHECK(line_show(f, { simple_key }, comDevelop) == LineShow::Hidden);

    // The page itself can be hidden; a changed setting does not bring it back.
    const std::set<std::string> changed{ simple_key };
    f.changed = f.unsaved = f.revealed = &changed;
    f.container_hidden = true;
    CHECK(show(f, simple_key) == LineShow::Hidden);
    CHECK_FALSE(line_hidden_by_user(f, { simple_key }, comSimple));
}

TEST_CASE("Frequent page: the file", "[CustomView]")
{
    // In its order, each once, a renamed setting under its present key, an unknown one kept.
    CHECK(frequent_in(R"(["wall_loops", 7, "layer_height", "", "wall_loops"])") == Keys{ "wall_loops", "layer_height" });
    CHECK(frequent_in(R"(["infill_extruder", "a_setting_of_a_later_version"])") == Keys{ "sparse_infill_filament", "a_setting_of_a_later_version" });
    // No list: the default.
    for (const std::string &list : Keys{ "null", "\"wall_loops\"", "{}", "[1, null]" }) {
        INFO(list);
        CHECK(frequent_in(list).empty());
    }
    CHECK(CustomViewFile::parse(R"({ "layouts": { "default": { "process": { "frequent": [3] } } } })").layout == CustomViewLayout());

    CustomViewLayout layout;
    layout.process.set_frequent("seam_gap", true);
    const std::string text = CustomViewFile::serialize(layout, "");
    CHECK(CustomViewFile::parse(text).layout == layout);
    layout.process.frequent = FrequentPage(1); // all removed is not the default
    const std::string none = CustomViewFile::serialize(layout, text);
    CHECK(CustomViewFile::parse(none).layout == layout);
    layout.process.frequent.reset();
    const std::string reset = CustomViewFile::serialize(layout, none);
    CHECK(CustomViewFile::parse(reset).layout == layout);
    CHECK(reset.find("frequent") == std::string::npos);

    // A value of a later version stays until the user changes the list.
    const std::string later = R"({ "version": 2, "layouts": { "default": { "process": { "frequent": { "pages": 2 } } } } })";
    CustomViewLayout  read  = CustomViewFile::parse(later).layout;
    read.process.hide_page("Others");
    CHECK(CustomViewFile::serialize(read, later).find("\"pages\"") != std::string::npos);

    ScratchDir        dir;
    const std::string file = (fs::path(dir.path) / "mine.json").string();
    layout.process.set_frequent("wall_loops", false);
    REQUIRE(CustomViewFile::export_file(file, layout));
    CustomViewFile::Content content;
    REQUIRE(CustomViewFile::import_file(file, content) == CustomViewFile::ImportError::None);
    CHECK(content.layout == layout);
}

TEST_CASE("Frequent page: a section's name", "[CustomView]")
{
    CHECK(clean_frequent_name("  My & <b>walls</b>\t ") == "My & <b>walls</b>");
    CHECK(clean_frequent_name("one\r\ntwo") == "one  two");
    for (const std::string &empty : Keys{ "", "   ", "\t\n", "\x01", "\xC2\xA0", "\xE3\x80\x80 \xE2\x80\x8B" })
        CHECK(clean_frequent_name(empty).empty());
    // Cut by characters, never inside one.
    std::string wall, sixty;
    for (size_t i = 0; i < max_frequent_name + 5; ++i) {
        wall += "\xE5\xA3\x81";
        if (i < max_frequent_name)
            sixty += "\xE5\xA3\x81";
    }
    CHECK(clean_frequent_name(wall) == sixty);
    CHECK(clean_frequent_name(std::string(max_frequent_name - 1, 'a') + " b") == std::string(max_frequent_name - 1, 'a'));
}

TEST_CASE("Frequent page: sections", "[CustomView]")
{
    CustomViewSets sets;
    CHECK(sets.add_frequent_section("  ").empty());
    CHECK(sets == CustomViewSets());

    const std::string mine = sets.add_frequent_section(" Mine "), again = sets.add_frequent_section("Mine");
    REQUIRE(sets.frequent_list().size() == 3);
    CHECK(mine != again); // the same name, another section
    CHECK(mine.front() != '#');
    CHECK(sets.frequent_list()[1].name == "Mine");
    CHECK(loose(sets.frequent_list()).size() == 4);

    sets.place_frequent("seam_gap", mine);
    sets.place_frequent("wall_loops", mine);
    sets.place_frequent("layer_height", mine, true);
    CHECK(sets.frequent_list()[1].keys == Keys{ "layer_height", "seam_gap", "wall_loops" });
    CHECK(loose(sets.frequent_list()) == Keys{ "sparse_infill_density", "enable_support" });
    sets.place_frequent("seam_gap", again);
    sets.place_frequent("seam_gap", "no such section");
    CHECK(sets.frequent_section_of("seam_gap") == 2);
    sets.place_frequent("wall_loops", ""); // out of its section
    CHECK(loose(sets.frequent_list()) == Keys{ "sparse_infill_density", "enable_support", "wall_loops" });
    sets.set_frequent("seam_gap", true); // it is there, and stays where it is
    CHECK(sets.frequent_section_of("seam_gap") == 2);
    {
        const CustomViewSets before = sets;
        sets.swap_frequent("seam_gap", "layer_height"); // of two sections
        CHECK(sets == before);
    }

    CHECK_FALSE(sets.can_move_frequent_section(mine, true)); // the settings without a section stay first
    CHECK_FALSE(sets.can_move_frequent_section(again, false));
    CHECK_FALSE(sets.can_move_frequent_section("", false));
    sets.move_frequent_section(mine, false);
    CHECK(sets.frequent_section(mine) == 2);
    CHECK(sets.frequent_list()[2].keys == Keys{ "layer_height" });

    CHECK_FALSE(sets.rename_frequent_section(mine, " "));
    CHECK_FALSE(sets.rename_frequent_section("", "a"));
    CHECK(sets.rename_frequent_section(mine, "#1 & more"));
    CHECK(sets.frequent_list()[2].name == "#1 & more");
    CHECK(sets.frequent_list()[2].id == mine);

    sets.remove_frequent_section(mine); // with its settings
    CHECK_FALSE(sets.on_frequent("layer_height"));
    sets.remove_frequent_section("");
    CHECK(sets.frequent_list().size() == 2);
    CHECK(loose(sets.frequent_list()).size() == 3);
    CHECK(sets.empty()); // nothing is hidden by it
}

TEST_CASE("Frequent page: a section of another page", "[CustomView]")
{
    CustomViewSets    sets;
    const std::string mine = sets.add_frequent_section("Mine");
    sets.place_frequent("seam_gap", mine);

    CHECK(sets.add_frequent_section("Quality", "Empty", {}).empty());
    const std::string walls = sets.add_frequent_section("Strength", "Walls", { "wall_loops", "seam_gap", "detect_thin_wall" });
    REQUIRE(sets.frequent_section(walls) == 2);
    const FrequentSection added = sets.frequent_list()[2];
    CHECK(added.name.empty()); // the title of its own page, in the user's language
    CHECK(added.page == "Strength");
    CHECK(added.section == "Walls");
    // What was there already moves into it.
    CHECK(added.keys == Keys{ "wall_loops", "seam_gap", "detect_thin_wall" });
    CHECK(loose(sets.frequent_list()) == Keys{ "layer_height", "sparse_infill_density", "enable_support" });
    CHECK(sets.frequent_list()[1].keys.empty());

    // Once more: the same section, renamed or not, gets what it lacks.
    CHECK(sets.rename_frequent_section(walls, "Shell"));
    sets.set_frequent("seam_gap", false);
    CHECK(sets.add_frequent_section("Strength", "Walls", { "wall_loops", "seam_gap" }) == walls);
    CHECK(sets.frequent_list().size() == 3);
    CHECK(sets.frequent_list()[2].name == "Shell");
    CHECK(sets.frequent_list()[2].keys == Keys{ "wall_loops", "detect_thin_wall", "seam_gap" });
    CHECK(sets.add_frequent_section("Quality", "Walls", { "layer_height" }) != walls); // another page's
}

TEST_CASE("Frequent page: the sections in the file", "[CustomView]")
{
    CustomViewLayout layout;
    layout.process.hide_page("Others");
    const std::string mine = layout.process.add_frequent_section("\xE5\xA3\x81 \"&\"");
    layout.process.place_frequent("seam_gap", mine);
    layout.process.add_frequent_section("Strength", "Walls", { "wall_loops", "detect_thin_wall" });
    layout.process.add_frequent_section("Empty");
    const std::string text = CustomViewFile::serialize(layout, "");
    CHECK(CustomViewFile::parse(text).layout == layout);
    CHECK(CustomViewFile::parse(text).version == 1);

    SECTION("a program without sections finds the plain list")
    {
        const json process = json::parse(text)["layouts"]["default"]["process"];
        CHECK(process["frequent"] == json(Keys{ "layer_height", "sparse_infill_density", "enable_support" }));
        // It changes the list and leaves the sections. A setting it added that is in a section stays there.
        json later = json::parse(text);
        later["layouts"]["default"]["process"]["frequent"] = Keys{ "seam_gap", "brim_width" };
        const FrequentPage page = CustomViewFile::parse(later.dump()).layout.process.frequent_list();
        CHECK(loose(page) == Keys{ "brim_width" });
        CHECK(page[1].keys == Keys{ "seam_gap" });
        // Or takes it back to the default.
        later["layouts"]["default"]["process"].erase("frequent");
        const CustomViewSets reset = CustomViewFile::parse(later.dump()).layout.process;
        CHECK(loose(reset.frequent_list()) == Keys{ "layer_height", "sparse_infill_density", "enable_support" });
        CHECK(reset.frequent_list().size() == 4);
    }
    SECTION("reset")
    {
        layout.process.frequent.reset();
        const std::string reset = CustomViewFile::serialize(layout, text);
        CHECK(reset.find("frequent") == std::string::npos);
        CHECK(CustomViewFile::parse(reset).layout == layout);
    }
    SECTION("what a later version says of a section stays")
    {
        json later = json::parse(text);
        later["layouts"]["default"]["process"]["frequent_sections"][0]["colour"] = "red";
        layout.process.move_frequent_section(mine, false);
        const json back = json::parse(CustomViewFile::serialize(layout, later.dump()))["layouts"]["default"]["process"]["frequent_sections"];
        CHECK(back[1]["colour"] == "red");
        CHECK(back[1]["id"] == mine);
        CHECK_FALSE(back[0].contains("colour"));
    }
    SECTION("broken ones")
    {
        for (const std::string &sections : Keys{ "7", "{}", "\"Walls\"", "[]", "[1, null, []]", R"([{ "name": 5 }])", R"([{ "name": " " }])" }) {
            INFO(sections);
            CHECK_FALSE(frequent_file("null", sections).process.frequent.has_value());
            CHECK(loose(frequent_file(R"(["wall_loops"])", sections).process.frequent_list()) == Keys{ "wall_loops" });
        }
        // Each setting once, a section without a name gives up its settings, ids are made where they are missing or taken.
        const std::string    list = R"(["wall_loops", "seam_gap"])";
        const std::string    bad  = R"([{ "id": "a", "name": " A ", "settings": ["seam_gap", 3, "infill_extruder"] },
                                        { "id": "a", "name": "B", "settings": ["seam_gap", "brim_width"] },
                                        { "name": "", "settings": ["layer_height"] },
                                        { "id": "#1", "page": "Quality", "section": "Seam", "settings": {} },
                                        { "id": "s3", "name": "C" }])";
        const CustomViewSets sets = frequent_file(list, bad).process;
        const FrequentPage  &page = sets.frequent_list();
        REQUIRE(page.size() == 5);
        CHECK(loose(page) == Keys{ "wall_loops", "layer_height" });
        CHECK(page[1].name == "A");
        CHECK(page[1].keys == Keys{ "seam_gap", "sparse_infill_filament" });
        CHECK(page[2].keys == Keys{ "brim_width" });
        CHECK(page[3].section == "Seam");
        std::set<std::string> ids;
        for (const FrequentSection &section : page)
            CHECK(ids.insert(section.id).second);
        CHECK(frequent_file(list, bad).process == sets); // the same each time it is read
    }
}

TEST_CASE("Custom view file: a layout comes back as it was", "[CustomView]")
{
    CustomViewLayout layout;
    layout.base = ViewChoice::Bambu;
    layout.process.hide_page("Others");
    layout.process.hide_section("Strength", "Top/bottom shells");
    layout.process.hide_key(simple_key);
    layout.process.show_key(own_key, false);
    layout.filament.hide_section("Cooling", "#1");
    layout.printer.hide_page("extruder");
    const std::string             text = CustomViewFile::serialize(layout, "");
    const CustomViewFile::Content back = CustomViewFile::parse(text);
    CHECK(back.ok);
    CHECK(back.version == CustomViewFile::version);
    CHECK(back.layout == layout);
    // The members as documented.
    const json document = json::parse(text);
    CHECK(document["active"] == "default");
    const json &stored = document["layouts"]["default"];
    CHECK(stored["base"] == "bambu");
    CHECK(stored["process"]["sections"]["Strength"]["hidden"] == json::array({ "Top/bottom shells" }));
    CHECK(stored["process"]["hidden_keys"] == json::array({ simple_key }));
    // Saved again without a change it is the same text.
    CHECK(CustomViewFile::serialize(layout, text) == text);

    layout.process.hide_section("Strength", "Top/bottom shells", false);
    layout.process.hide_page("Others", false);
    CHECK(CustomViewFile::parse(CustomViewFile::serialize(layout, text)).layout == layout);
}

TEST_CASE("Custom view file: what this version does not know stays", "[CustomView]")
{
    const std::string later = R"({ "version": 7, "active": "mine", "colour": "blue", "layouts": {
        "other": { "base": "basic", "process": { "hidden_keys": ["seam_gap"] } },
        "mine": { "base": "expert", "icon": 3,
            "process": { "page_order": ["Speed", "Quality"], "hidden_pages": ["Support"],
                         "sections": { "Quality": { "order": ["Seam", "Walls"], "hidden": ["Ironing"] }, "Speed": { "order": ["A"] } },
                         "line_order": { "Quality": { "Seam": ["seam_gap"] } },
                         "hidden_keys": ["a_setting_of_a_later_version", "wall_loops"] },
            "filament": { "hidden_pages": { "Cooling": "sometimes" } } } } })";
    CustomViewFile::Content content = CustomViewFile::parse(later);
    REQUIRE(content.ok);
    CHECK(content.version == 7);
    CHECK(content.layout.base == ViewChoice::Advanced);
    CHECK(content.layout.process.page_hidden("Support"));
    CHECK(content.layout.process.section_hidden("Quality", "Ironing"));
    CHECK(content.layout.process.hidden_keys == std::set<std::string>{ "a_setting_of_a_later_version", "wall_loops" });
    CHECK(content.layout.filament.empty());

    content.layout.process.hide_section("Quality", "Ironing", false);
    content.layout.process.hide_key("seam_gap");
    const json after = json::parse(CustomViewFile::serialize(content.layout, later));
    json       want  = json::parse(later);
    want["layouts"]["mine"]["process"]["sections"]["Quality"].erase("hidden");
    want["layouts"]["mine"]["process"]["hidden_keys"] = json::array({ "a_setting_of_a_later_version", "seam_gap", "wall_loops" });
    CHECK(after == want);
}

TEST_CASE("Custom view file: a renamed setting stays hidden", "[CustomView]")
{
    CHECK(CustomViewFile::present_key("infill_extruder") == "sparse_infill_filament");
    CHECK(CustomViewFile::present_key(simple_key) == simple_key);
    CHECK(CustomViewFile::present_key("no_such_setting") == "no_such_setting");
    const std::string old = R"({ "version": 1, "layouts": { "default": { "process": { "hidden_keys": ["infill_extruder"] } } } })";
    CustomViewLayout  layout = CustomViewFile::parse(old).layout;
    CHECK(layout.process.hidden_keys == std::set<std::string>{ "sparse_infill_filament" });
}

TEST_CASE("Custom view file: a hidden and ticked setting is hidden", "[CustomView]")
{
    const CustomViewLayout layout =
        CustomViewFile::parse(R"({ "layouts": { "default": { "process": { "hidden_keys": ["seam_gap"], "shown_keys": ["seam_gap", "wall_loops"] } } } })")
            .layout;
    CHECK(layout.process.shown_keys == std::set<std::string>{ "wall_loops" });
}

TEST_CASE("Custom view file: no layout file", "[CustomView]")
{
    const std::vector<std::string> texts{ "", "{", "[]", "null", "17", "\"layouts\"", "{}", R"({ "version": 1 })", R"({ "layouts": [] })",
                                          std::string("\0\0\0\0", 4), "{ \"layouts\": {} } trailing" };
    for (const std::string &text : texts) {
        INFO(text);
        const CustomViewFile::Content content = CustomViewFile::parse(text);
        CHECK_FALSE(content.ok);
        CHECK(content.layout == CustomViewLayout());
    }
    const std::string too_long = "{ \"layouts\": {}, \"a\": \"" + std::string(CustomViewFile::max_size, 'a') + "\" }";
    CHECK_FALSE(CustomViewFile::parse(too_long).ok);
    // Odd values inside one are passed over.
    const CustomViewFile::Content odd = CustomViewFile::parse(
        R"({ "version": "x", "active": 4, "layouts": { "default": { "base": 5, "process": [], "filament": { "sections": { "A": 1, "B": { "hidden": [2, "", "C"] } } } } } })");
    CHECK(odd.ok);
    CHECK(odd.layout.process.empty());
    CHECK(odd.layout.filament.hidden_sections == std::map<std::string, std::set<std::string>>{ { "B", { "C" } } });
}

TEST_CASE("Custom view store: the file is read, written and kept in step", "[CustomView]")
{
    ScratchDir      dir;
    CustomViewStore store;
    store.open(dir.file());
    CHECK(store.state() == CustomViewStore::State::Missing);
    CHECK_FALSE(store.has_layout());

    CHECK(store.update([](CustomViewLayout &l) { l.base = ViewChoice::Basic; l.process.hide_key("seam_gap"); }));
    CHECK(store.state() == CustomViewStore::State::Read);
    CHECK(store.has_layout());

    SECTION("another EdgeSlicer on the same folder")
    {
        CustomViewStore other;
        other.open(dir.file());
        CHECK(other.layout() == store.layout());
        CHECK(other.update([](CustomViewLayout &l) { l.process.hide_page("Others"); }));
        // This one changes something else: both changes are there.
        CHECK(store.update([](CustomViewLayout &l) { l.filament.hide_page("Notes"); }));
        CHECK(store.layout().process.page_hidden("Others"));
        CHECK(other.refresh());
        CHECK(other.layout() == store.layout());
        CHECK_FALSE(other.refresh());
    }
    SECTION("a file that cannot be written keeps the change for this run")
    {
        boost::system::error_code ec;
        fs::remove(dir.file(), ec);
        fs::remove_all(dir.path, ec);
        std::string error;
        CHECK_FALSE(store.update([](CustomViewLayout &l) { l.process.hide_page("Speed"); }, &error));
        CHECK_FALSE(error.empty());
        CHECK(store.layout().process.page_hidden("Speed"));
        CHECK(store.layout().process.hidden_keys.count("seam_gap") == 1);
        CHECK(store.has_layout());
        CHECK_FALSE(store.refresh());
        fs::create_directories(dir.path);
        CHECK(store.update([](CustomViewLayout &) {}));
        CustomViewStore again;
        again.open(dir.file());
        CHECK(again.layout().process.page_hidden("Speed"));
    }
}

TEST_CASE("Custom view store: a file broken while EdgeSlicer runs changes nothing on screen", "[CustomView]")
{
    ScratchDir      dir;
    CustomViewStore store;
    store.open(dir.file());
    REQUIRE(store.update([](CustomViewLayout &l) { l.process.hide_page("Others"); }));
    dir.write("garbage");
    CHECK_FALSE(store.refresh());
    CHECK(store.state() == CustomViewStore::State::Damaged);
    CHECK(store.has_layout());
    CHECK(store.layout().process.page_hidden("Others"));
}

TEST_CASE("Custom view store: a damaged file shows the default and is kept aside", "[CustomView]")
{
    ScratchDir dir;
    dir.write("{ \"version\": 1, \"layou");
    CustomViewStore store;
    store.open(dir.file());
    CHECK(store.state() == CustomViewStore::State::Damaged);
    CHECK_FALSE(store.has_layout());
    CHECK(store.layout() == CustomViewLayout());
    CHECK(dir.read() == "{ \"version\": 1, \"layou"); // reading leaves it alone
    CHECK(store.take_damaged_copy().empty());
    CHECK(store.update([](CustomViewLayout &l) { l.process.hide_page("Speed"); }));
    CHECK(store.state() == CustomViewStore::State::Read);
    const std::string kept = store.take_damaged_copy();
    CHECK(kept == dir.file() + ".bad");
    CHECK(store.take_damaged_copy().empty()); // said once
    std::string text;
    Slic3r::load_string_file(kept, text);
    CHECK(text == "{ \"version\": 1, \"layou");
    CustomViewStore again;
    again.open(dir.file());
    CHECK(again.layout().process.page_hidden("Speed"));
}

TEST_CASE("Custom view store: copies before a change", "[CustomView]")
{
    ScratchDir      dir;
    CustomViewStore store;
    store.open(dir.file());
    REQUIRE(store.update([](CustomViewLayout &l) { l.process.hide_page("Speed"); }, nullptr, true));
    CHECK_FALSE(fs::exists(store.backup_path())); // nothing there to keep yet
    REQUIRE(store.update([](CustomViewLayout &l) { l.process.hide_page("Others"); }, nullptr, true));
    REQUIRE(store.update([](CustomViewLayout &l) { l.process.hide_page("Quality"); }));
    CustomViewFile::Content kept;
    REQUIRE(CustomViewFile::import_file(store.backup_path(), kept) == CustomViewFile::ImportError::None);
    CHECK(kept.layout.process.hidden_pages == std::set<std::string>{"Speed"});

    // The file of a newer version: copied once, as it was.
    const std::string newer = R"({"version": 7, "layouts": {"default": {"base": "basic", "wheels": 4}}})";
    dir.write(newer);
    REQUIRE(store.update([](CustomViewLayout &) {}));
    const std::string copy = (fs::path(dir.path) / "custom_view.v7.json").string();
    REQUIRE(store.update([](CustomViewLayout &l) { l.process.hide_page("Others"); }));
    REQUIRE(store.update([](CustomViewLayout &l) { l.process.hide_page("Speed"); }));
    std::string text;
    Slic3r::load_string_file(copy, text);
    CHECK(text.find("Others") == std::string::npos);
    CHECK(text.find("\"wheels\"") != std::string::npos);
    CHECK(dir.read().find("\"wheels\"") != std::string::npos);
}

TEST_CASE("Custom view file: export and import", "[CustomView]")
{
    ScratchDir       dir;
    CustomViewLayout layout;
    layout.base = ViewChoice::Bambu;
    layout.process.hide_section("Quality", "Seam");
    layout.printer.hide_key("nozzle_type");
    const std::string file = (fs::path(dir.path) / "mine.json").string();
    REQUIRE(CustomViewFile::export_file(file, layout));
    CustomViewFile::Content content;
    REQUIRE(CustomViewFile::import_file(file, content) == CustomViewFile::ImportError::None);
    CHECK(content.layout == layout);

    std::string error;
    CHECK_FALSE(CustomViewFile::export_file((fs::path(dir.path) / "none" / "mine.json").string(), layout, &error));
    CHECK_FALSE(error.empty());
    CHECK(CustomViewFile::import_file(file + "x", content) == CustomViewFile::ImportError::Unreadable);
    // Another program's file, a file with no layout in it, a layout of another type, and one too large to be one.
    for (const std::string &text : {std::string(R"({"name": "0.20mm Standard", "layer_height": "0.2"})"), std::string(R"({"layouts": {}})"),
                                    std::string(R"({"layouts": {"default": 5}})"), std::string("PK\x03\x04"),
                                    R"({"layouts": {"default": {}}})" + std::string(CustomViewFile::max_size, ' ')}) {
        INFO(text.substr(0, 60));
        dir.write(text);
        CHECK(CustomViewFile::import_file(dir.file(), content) == CustomViewFile::ImportError::NoLayout);
    }
}
