#include <catch2/catch.hpp>

#include "libslic3r/CustomViewEdit.hpp"

// The "Customize view" window's edits (CustomViewEdit.hpp), on a small process tab: Quality with two sections, Strength
// with one that is mostly Advanced, Others with a section of buttons only.

using namespace Slic3r;
using Tick = CustomViewEditor::Tick;

namespace {

constexpr CustomViewKind Proc = CustomViewKind::Process;
enum { Quality, Strength, Others, Frequent };

CustomViewCatalogue catalogue()
{
    CustomViewCatalogue c;
    c.process = {
        {"Quality",
         {{"Layer height", {{{"layer_height"}, comSimple}, {{"initial_layer_print_height"}, comSimple}}},
          {"Seam", {{{"seam_position"}, comSimple}, {{"seam_gap"}, comAdvanced}, {{"wipe_speed#0", "wipe_speed#1"}, comAdvanced}}}}},
        {"Strength", {{"Walls", {{{"wall_loops"}, comSimple}, {{"detect_thin_wall"}, comAdvanced}}}}},
        {"Others", {{"Support sets", {}}}},
        {"Frequent", {}},
    };
    return c;
}

CustomViewEditor editor(ViewChoice base = ViewChoice::Advanced, CustomViewLayout layout = {})
{
    layout.base = base;
    return CustomViewEditor(catalogue(), layout, false, false);
}

} // namespace

TEST_CASE("Customize view: ticks follow the base", "[CustomView]")
{
    CustomViewEditor e = editor();
    CHECK(e.page_tick(Proc, Quality) == Tick::On);
    CHECK(e.page_tick(Proc, Others) == Tick::On);
    CHECK(e.page_tick(Proc, Frequent) == Tick::On);

    e.set_base(ViewChoice::Basic);
    CHECK(e.section_tick(Proc, Quality, 0) == Tick::On);
    CHECK(e.section_tick(Proc, Quality, 1) == Tick::Part);
    CHECK(e.page_tick(Proc, Quality) == Tick::Part);
    CHECK_FALSE(e.row_ticked(Proc, Quality, 1, 1));
    // The base hides it, not the user.
    CHECK_FALSE(e.row_hidden_by_user(Proc, Quality, 1, 1));
    CHECK(e.hidden_on_page(Proc, Quality) == 0);

    // Ticking a setting the base hides adds it, unticking goes back to the base.
    REQUIRE(e.click_row(Proc, Quality, 1, 1));
    CHECK(e.row_ticked(Proc, Quality, 1, 1));
    CHECK(e.layout().process.shown_keys == std::set<std::string>{"seam_gap"});
    REQUIRE(e.click_row(Proc, Quality, 1, 1));
    CHECK(e.layout().process.empty());
}

TEST_CASE("Customize view: a setting hides by its first option", "[CustomView]")
{
    CustomViewEditor e = editor();
    REQUIRE(e.click_row(Proc, Quality, 1, 2));
    CHECK(e.layout().process.hidden_keys == std::set<std::string>{"wipe_speed"});
    CHECK(e.section_tick(Proc, Quality, 1) == Tick::Part);
    CHECK(e.page_tick(Proc, Quality) == Tick::Part);
    CHECK(e.row_hidden_by_user(Proc, Quality, 1, 2));
    CHECK(e.hidden_on_page(Proc, Quality) == 1);
    REQUIRE(e.click_row(Proc, Quality, 1, 2));
    CHECK(e.layout().process.empty());
}

TEST_CASE("Customize view: a hidden section remembers what was hidden in it", "[CustomView]")
{
    CustomViewLayout layout;
    layout.process.hide_key("seam_gap");
    layout.process.hide_section("Quality", "Seam");
    CustomViewEditor e = editor(ViewChoice::Advanced, layout);
    CHECK(e.section_tick(Proc, Quality, 1) == Tick::Off);
    CHECK(e.hidden_on_page(Proc, Quality) == 3);

    REQUIRE(e.click_section(Proc, Quality, 1)); // back as it was
    CHECK(e.section_tick(Proc, Quality, 1) == Tick::Part);
    CHECK_FALSE(e.row_ticked(Proc, Quality, 1, 1));
    REQUIRE(e.click_section(Proc, Quality, 1)); // all of it
    CHECK(e.section_tick(Proc, Quality, 1) == Tick::On);
    REQUIRE(e.click_section(Proc, Quality, 1)); // off
    CHECK(e.section_tick(Proc, Quality, 1) == Tick::Off);
    CHECK(e.layout().process.section_hidden("Quality", "Seam"));
}

TEST_CASE("Customize view: one setting of a hidden page or section comes back alone", "[CustomView]")
{
    CustomViewLayout layout;
    layout.process.hide_page("Quality");
    CustomViewEditor e = editor(ViewChoice::Advanced, layout);
    CHECK(e.page_tick(Proc, Quality) == Tick::Off);

    REQUIRE(e.click_row(Proc, Quality, 1, 0));
    CHECK(e.row_ticked(Proc, Quality, 1, 0));
    CHECK_FALSE(e.row_ticked(Proc, Quality, 1, 1));
    CHECK_FALSE(e.row_ticked(Proc, Quality, 1, 2));
    CHECK(e.section_tick(Proc, Quality, 0) == Tick::Off);
    CHECK(e.page_tick(Proc, Quality) == Tick::Part);
    CHECK_FALSE(e.layout().process.page_hidden("Quality"));

    // The same for a section of a hidden page.
    CustomViewEditor f = editor(ViewChoice::Advanced, layout);
    REQUIRE(f.click_section(Proc, Quality, 0));
    CHECK(f.section_tick(Proc, Quality, 0) == Tick::On);
    CHECK(f.section_tick(Proc, Quality, 1) == Tick::Off);
}

TEST_CASE("Customize view: a page", "[CustomView]")
{
    CustomViewEditor e = editor();
    REQUIRE(e.click_page(Proc, Strength));
    CHECK(e.page_tick(Proc, Strength) == Tick::Off);
    CHECK(e.hidden_on_page(Proc, Strength) == 2);
    REQUIRE(e.click_page(Proc, Strength));
    CHECK(e.page_tick(Proc, Strength) == Tick::On);
    CHECK(e.layout().process.empty());

    // The objects' own page, and a section without settings.
    REQUIRE(e.click_page(Proc, Frequent));
    CHECK(e.page_tick(Proc, Frequent) == Tick::Off);
    REQUIRE(e.click_section(Proc, Others, 0));
    CHECK(e.page_tick(Proc, Others) == Tick::Off);

    // Ticking a partly ticked page ticks what its base hides, too.
    CustomViewEditor basic = editor(ViewChoice::Basic);
    REQUIRE(basic.click_page(Proc, Quality));
    CHECK(basic.page_tick(Proc, Quality) == Tick::On);
    CHECK(basic.layout().process.shown_keys == std::set<std::string>{"seam_gap", "wipe_speed"});
}

TEST_CASE("Customize view: the last page cannot be hidden", "[CustomView]")
{
    CustomViewEditor e = editor();
    REQUIRE(e.click_page(Proc, Strength));
    REQUIRE(e.click_page(Proc, Others));
    const CustomViewLayout before = e.layout();
    CHECK_FALSE(e.click_page(Proc, Quality)); // "Frequent" is a page of other tabs and does not count
    CHECK(e.layout() == before);

    // Nor by way of its sections and settings.
    REQUIRE(e.click_section(Proc, Quality, 1));
    CHECK_FALSE(e.click_section(Proc, Quality, 0));
    REQUIRE(e.click_row(Proc, Quality, 0, 0));
    CHECK_FALSE(e.click_row(Proc, Quality, 0, 1));
    CHECK(e.row_ticked(Proc, Quality, 0, 1));
}

TEST_CASE("Customize view: undo, redo and reset", "[CustomView]")
{
    CustomViewEditor e = editor();
    CHECK_FALSE(e.can_undo());
    e.set_base(ViewChoice::Advanced); // no change, no step
    CHECK_FALSE(e.can_undo());

    REQUIRE(e.click_row(Proc, Quality, 0, 0));
    REQUIRE(e.click_page(Proc, Strength));
    e.set_base(ViewChoice::Bambu);
    const CustomViewLayout last = e.layout();
    e.undo();
    CHECK(e.layout().base == ViewChoice::Advanced);
    e.undo();
    e.undo();
    CHECK_FALSE(e.can_undo());
    CHECK(e.layout() == CustomViewLayout());
    e.redo();
    e.redo();
    e.redo();
    CHECK(e.layout() == last);
    CHECK_FALSE(e.can_redo());

    // Only the page asked for.
    e.reset_page(Proc, Quality);
    CHECK(e.layout().process.hidden_keys.empty());
    CHECK(e.layout().process.page_hidden("Strength"));
    e.reset_all();
    CHECK(e.layout().process.empty());
    CHECK(e.layout().base == ViewChoice::Bambu);

    // A new edit after an undo forgets what was undone.
    e.undo();
    REQUIRE(e.can_redo());
    REQUIRE(e.click_row(Proc, Quality, 0, 0));
    CHECK_FALSE(e.can_redo());
}

TEST_CASE("Customize view: the Frequent page", "[CustomView]")
{
    const auto names = [](const CustomViewEditor &e) {
        std::vector<std::string> out;
        const auto places = e.frequent();
        for (const CustomViewEditor::Place &at : places.front())
            out.push_back(e.catalogue().process[at.page].sections[at.section].rows[at.row].key());
        return out;
    };
    using Keys = std::vector<std::string>;
    // Two of the default four are no rows of this catalogue.
    CustomViewEditor e = editor();
    CHECK(names(e) == Keys{ "layer_height", "wall_loops" });

    e.set_frequent("seam_gap", true);
    CHECK(names(e) == Keys{ "layer_height", "wall_loops", "seam_gap" });
    CHECK(e.on_frequent("seam_gap"));
    CHECK_FALSE(e.can_move_frequent("layer_height", true));
    CHECK_FALSE(e.can_move_frequent("seam_gap", false));
    CHECK_FALSE(e.can_move_frequent("seam_position", true));
    // Past the next row there is to see, the others keep their places.
    e.move_frequent("wall_loops", true);
    CHECK(names(e) == Keys{ "wall_loops", "layer_height", "seam_gap" });
    CHECK(e.frequent_list().front().keys == Keys{ "wall_loops", "sparse_infill_density", "layer_height", "enable_support", "seam_gap" });
    e.set_frequent("layer_height", false);
    CHECK(names(e) == Keys{ "wall_loops", "seam_gap" });

    SECTION("undo and redo")
    {
        e.undo();
        e.undo();
        CHECK(names(e) == Keys{ "layer_height", "wall_loops", "seam_gap" });
        e.undo();
        CHECK_FALSE(e.can_undo());
        CHECK(e.layout() == CustomViewLayout());
        e.redo();
        CHECK(e.on_frequent("seam_gap"));
    }
    SECTION("another page's reset leaves it, its own takes it back")
    {
        e.reset_page(Proc, Quality);
        CHECK(names(e) == Keys{ "wall_loops", "seam_gap" });
        REQUIRE(e.click_page(Proc, Frequent));
        e.reset_page(Proc, Frequent);
        CHECK(e.layout() == CustomViewLayout());
    }
    SECTION("reset all")
    {
        e.reset_all();
        CHECK(e.layout() == CustomViewLayout());
    }
    SECTION("it is not the page that has to stay")
    {
        REQUIRE(e.click_page(Proc, Strength));
        REQUIRE(e.click_page(Proc, Others));
        CHECK_FALSE(e.click_page(Proc, Quality));
    }
    SECTION("a row that cannot be copied")
    {
        CustomViewCatalogue c = catalogue();
        c.process[Quality].sections[1].rows[1].can_copy = false;
        CHECK(names(CustomViewEditor(c, e.layout(), false, false)) == Keys{ "wall_loops" });
    }
}

TEST_CASE("Customize view: sections on the Frequent page", "[CustomView]")
{
    using Keys = std::vector<std::string>;
    CustomViewEditor  e    = editor();
    const std::string mine = e.new_frequent_section("Mine", "seam_gap");
    REQUIRE(e.frequent_list().size() == 2);
    CHECK(e.frequent_list()[1].keys == Keys{ "seam_gap" });
    e.undo(); // one step
    CHECK(e.layout() == CustomViewLayout());
    e.redo();
    CHECK(e.new_frequent_section("").empty());

    SECTION("settings move across")
    {
        // The last one there is to see of those without a section; "enable_support" is no row here.
        REQUIRE(e.can_move_frequent("wall_loops", false));
        e.move_frequent("wall_loops", false);
        CHECK(e.frequent_list()[1].keys == Keys{ "wall_loops", "seam_gap" });
        e.move_frequent("wall_loops", false);
        CHECK(e.frequent_list()[1].keys == Keys{ "seam_gap", "wall_loops" });
        CHECK_FALSE(e.can_move_frequent("wall_loops", false));
        e.move_frequent("seam_gap", true);
        CHECK(e.frequent_list().front().keys.back() == "seam_gap");
        REQUIRE(e.frequent().size() == 2);
        CHECK(e.frequent()[1].size() == 1);
        CHECK_FALSE(e.can_move_frequent("layer_height", true));
        e.place_frequent("layer_height", mine);
        CHECK(e.frequent_list()[1].keys == Keys{ "wall_loops", "layer_height" });
    }
    SECTION("rename, order and remove, each with undo")
    {
        const std::string other = e.new_frequent_section("Mine");
        CHECK(e.rename_frequent_section(other, "Other"));
        CHECK_FALSE(e.rename_frequent_section(other, "  "));
        e.move_frequent_section(other, true);
        CHECK(e.frequent_list()[1].id == other);
        e.undo();
        CHECK(e.frequent_list()[2].name == "Other");
        e.undo();
        CHECK(e.frequent_list()[2].name == "Mine");
        const CustomViewLayout before = e.layout();
        e.remove_frequent_section(mine);
        CHECK_FALSE(e.on_frequent("seam_gap"));
        e.undo();
        CHECK(e.layout() == before);
    }
    SECTION("a whole section")
    {
        REQUIRE(e.can_add_to_frequent(Quality, 1));
        const std::string seam = e.add_to_frequent(Quality, 1);
        REQUIRE(e.frequent_list().size() == 3);
        CHECK(e.frequent_list()[2].id == seam);
        CHECK(e.frequent_list()[2].keys == Keys{ "seam_position", "seam_gap", "wipe_speed" });
        CHECK(e.frequent_list()[1].keys.empty());
        CHECK_FALSE(e.can_add_to_frequent(Quality, 1)); // all of it is there
        e.undo();
        CHECK(e.frequent_list()[1].keys == Keys{ "seam_gap" });

        CHECK_FALSE(e.can_add_to_frequent(Others, 0)); // buttons only
        // What the user or the base hides stays out, unlike a section that is hidden as a whole.
        REQUIRE(e.click_row(Proc, Quality, 1, 0));
        REQUIRE(e.click_section(Proc, Strength, 0));
        CHECK(e.rows_for_frequent(Quality, 1) == Keys{ "seam_gap", "wipe_speed" });
        CHECK(e.rows_for_frequent(Strength, 0) == Keys{ "wall_loops", "detect_thin_wall" });
        e.set_base(ViewChoice::Basic);
        CHECK(e.rows_for_frequent(Strength, 0) == Keys{ "wall_loops" });
        CHECK_FALSE(e.can_add_to_frequent(Quality, 1));

        CustomViewCatalogue c = catalogue();
        c.process[Strength].sections[0].rows[0].can_copy = false;
        CHECK(CustomViewEditor(c, {}, false, false).rows_for_frequent(Strength, 0) == Keys{ "detect_thin_wall" });
    }
    SECTION("reset")
    {
        e.reset_page(Proc, Quality);
        CHECK(e.frequent_list().size() == 2);
        e.reset_page(Proc, Frequent);
        CHECK(e.layout() == CustomViewLayout());
        e.undo();
        CHECK(e.frequent_list().size() == 2);
        e.reset_all();
        CHECK(e.layout() == CustomViewLayout());
    }
}

TEST_CASE("Customize view: shown and hidden by name keep what is inside", "[CustomView]")
{
    CustomViewEditor e = editor();
    REQUIRE(e.set_shown(Proc, Quality, 1, 1, false));
    REQUIRE(e.set_shown(Proc, Quality, 1, -1, false));
    REQUIRE(e.set_shown(Proc, Quality, -1, -1, false));
    CHECK(e.page_tick(Proc, Quality) == Tick::Off);
    CHECK(e.layout().process.hidden_keys == std::set<std::string>{"seam_gap"});
    // Twice is once.
    const CustomViewLayout before = e.layout();
    REQUIRE(e.set_shown(Proc, Quality, -1, -1, false));
    CHECK(e.layout() == before);

    REQUIRE(e.set_shown(Proc, Quality, -1, -1, true));
    CHECK(e.section_tick(Proc, Quality, 1) == Tick::Off);
    REQUIRE(e.set_shown(Proc, Quality, 1, -1, true));
    CHECK(e.section_tick(Proc, Quality, 1) == Tick::Part);
    REQUIRE(e.set_shown(Proc, Quality, 1, 1, true));
    CHECK(e.layout().process.empty());

    REQUIRE(e.set_shown(Proc, Strength, -1, -1, false));
    REQUIRE(e.set_shown(Proc, Others, -1, -1, false));
    CHECK_FALSE(e.set_shown(Proc, Quality, -1, -1, false));
}
