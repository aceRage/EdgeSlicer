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
