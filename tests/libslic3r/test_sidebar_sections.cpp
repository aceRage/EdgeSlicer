// The sections of the Prepare sidebar that move on their own (SidebarSections.hpp).

#include <catch2/catch.hpp>

#include "libslic3r/SidebarSections.hpp"

#include <array>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

using namespace Slic3r::SidebarSections;

namespace Slic3r {
namespace SidebarSections {
std::ostream &operator<<(std::ostream &os, const Rect &r) { return os << r.x << "," << r.y << " " << r.w << "x" << r.h; }
std::ostream &operator<<(std::ostream &os, Section section) { return os << name(section); }
} // namespace SidebarSections
} // namespace Slic3r

TEST_CASE("A floating window opens where its title bar can be taken", "[SidebarSections]")
{
    const Rect              main{0, 0, 1920, 1040};
    const Rect              left{-2560, 0, 2560, 1400};
    const std::vector<Rect> both{main, left};
    const std::vector<Rect> one{main};

    SECTION("On a screen that is there it stays")
    {
        CHECK(rect_on_screens({100, 100, 400, 900}, one, 30, 80) == Rect{100, 100, 400, 900});
        CHECK(rect_on_screens({-2000, 50, 400, 900}, both, 30, 80) == Rect{-2000, 50, 400, 900});
        // Partly off a side, or longer than the screen: that is how the user left it.
        CHECK(rect_on_screens({1800, 100, 400, 900}, one, 30, 80) == Rect{1800, 100, 400, 900});
        CHECK(rect_on_screens({100, 500, 400, 900}, one, 30, 80) == Rect{100, 500, 400, 900});
    }
    SECTION("Its screen is gone")
    {
        CHECK(rect_on_screens({-2000, 50, 400, 900}, one, 30, 80) == Rect{0, 50, 400, 900});
        CHECK(rect_on_screens({5000, 5000, 400, 900}, one, 30, 80) == Rect{1520, 140, 400, 900});
    }
    SECTION("Too little of the title bar is left")
    {
        CHECK(rect_on_screens({1890, 100, 400, 900}, one, 30, 80) == Rect{1520, 100, 400, 900});
        CHECK(rect_on_screens({100, -200, 400, 900}, one, 30, 80) == Rect{100, 0, 400, 900});
        CHECK(rect_on_screens({100, 1030, 400, 900}, one, 30, 80) == Rect{100, 140, 400, 900});
        // A window narrower than the part to take needs all of its title bar.
        CHECK(rect_on_screens({1900, 100, 50, 60}, one, 30, 80) == Rect{1870, 100, 50, 60});
    }
    SECTION("It goes to the screen it is mostly on")
    {
        CHECK(rect_on_screens({-600, -200, 400, 900}, both, 30, 80) == Rect{-600, 0, 400, 900});
    }
    SECTION("A window larger than the screen shrinks when it is moved")
    {
        CHECK(rect_on_screens({-3000, -50, 2200, 1500}, one, 30, 80) == Rect{0, 0, 1920, 1040});
    }
    SECTION("No screen known: nothing to go by") { CHECK(rect_on_screens({5, 5, 10, 10}, {}, 30, 80) == Rect{5, 5, 10, 10}); }
}

namespace {

using Column = std::vector<Section>;
constexpr Section Printer = Section::Printer, Filaments = Section::Filaments, Process = Section::Process;

Arrangement arranged(const Column &first, const Column &second = {}, const Column &third = {})
{
    return Arrangement::from_columns({first, second, third});
}

void check_columns(const Arrangement &a, const Column &first, const Column &second = {}, const Column &third = {})
{
    CHECK(a.column(0) == first);
    CHECK(a.column(1) == second);
    CHECK(a.column(2) == third);
}

Placement docked(Side side, int layer = 0, int row = 0, int width = 400)
{
    Placement p;
    p.side  = side;
    p.layer = layer;
    p.row   = row;
    p.width = width;
    return p;
}

Placement in_window(const Rect &window)
{
    Placement p;
    p.floating = true;
    p.window   = window;
    return p;
}

} // namespace

TEST_CASE("A section gets a column of its own and comes back", "[SidebarSections]")
{
    Arrangement a;
    check_columns(a, {Printer, Filaments, Process});
    CHECK(a.is_default());

    CHECK(a.own_column(Filaments) == 1);
    check_columns(a, {Printer, Process}, {Filaments});
    CHECK_FALSE(a.is_default());
    CHECK(a.alone(Filaments));
    CHECK_FALSE(a.alone(Printer));

    SECTION("Alone already: the same column") { CHECK(a.own_column(Filaments) == 1); }
    SECTION("Every section on its own")
    {
        CHECK(a.own_column(Process) == 2);
        check_columns(a, {Printer}, {Filaments}, {Process});
        CHECK(a.own_column(Printer) == 0);
        CHECK(a.to_sidebar(Filaments));
        check_columns(a, {Printer, Filaments}, {}, {Process});
        // A free column between two used ones is taken again.
        CHECK(a.own_column(Printer) == 1);
        check_columns(a, {Filaments}, {Printer}, {Process});
        // Back at its usual place, above what usually stands below it.
        CHECK(a.to_sidebar(Printer));
        CHECK(a.to_sidebar(Process));
        CHECK(a.is_default());
    }
    SECTION("Back between the other two")
    {
        CHECK(a.to_sidebar(Filaments));
        CHECK(a.is_default());
        CHECK_FALSE(a.to_sidebar(Filaments));
    }
}

TEST_CASE("Sections change places within a column", "[SidebarSections]")
{
    Arrangement a;
    CHECK_FALSE(a.can_move(Printer, -1));
    CHECK(a.can_move(Printer, 1));
    CHECK_FALSE(a.can_move(Process, 1));
    CHECK(a.move(Process, -1));
    check_columns(a, {Printer, Process, Filaments});
    CHECK_FALSE(a.is_default());
    CHECK(a.move(Printer, 1));
    check_columns(a, {Process, Printer, Filaments});
    CHECK_FALSE(a.move(Process, -1));
    a.own_column(Filaments);
    CHECK_FALSE(a.can_move(Filaments, -1));
    CHECK_FALSE(a.can_move(Filaments, 1));
    CHECK(a.to_sidebar(Filaments));
    check_columns(a, {Process, Printer, Filaments});
}

TEST_CASE("A column dropped on another one joins it", "[SidebarSections]")
{
    SECTION("Onto the sidebar, which stays where it is")
    {
        Arrangement a = arranged({Printer, Process}, {Filaments});
        CHECK(a.merge(1, 0, true) == 0);
        check_columns(a, {Filaments, Printer, Process});
        a = arranged({Printer, Process}, {Filaments});
        CHECK(a.merge(1, 0, false) == 0);
        check_columns(a, {Printer, Process, Filaments});
    }
    SECTION("The sidebar onto another column: the sidebar is there now")
    {
        Arrangement a = arranged({Printer, Process}, {Filaments});
        CHECK(a.merge(0, 1, true) == 1);
        check_columns(a, {Printer, Process, Filaments});
    }
    SECTION("With a third column, the one with the first section becomes the sidebar")
    {
        Arrangement a = arranged({Process}, {Filaments}, {Printer});
        CHECK(a.merge(0, 1, false) == 2);
        check_columns(a, {Printer}, {Filaments, Process}, {});
        CHECK(a.merge(1, 0, false) == 0);
        CHECK(a.is_default());
    }
    SECTION("Nothing to join")
    {
        Arrangement a;
        CHECK(a.merge(0, 0, true) == 0);
        CHECK(a.merge(0, 1, true) == 0);
        CHECK(a.merge(1, 0, true) == 0);
        CHECK(a.merge(5, 0, true) == 0);
        CHECK(a.is_default());
    }
}

TEST_CASE("Saved columns always hold every section once", "[SidebarSections]")
{
    check_columns(arranged({}, {}, {}), {Printer, Filaments, Process});
    check_columns(arranged({Process}, {}, {}), {Printer, Filaments, Process});
    check_columns(arranged({}, {Process}, {}), {Printer, Filaments}, {Process});
    check_columns(arranged({Printer, Printer}, {Printer, Filaments}, {Filaments, Process}), {Printer}, {Filaments}, {Process});
    // The sidebar is never empty.
    check_columns(arranged({}, {Filaments, Process}, {Printer}), {Printer}, {Filaments, Process}, {});
}

TEST_CASE("Two columns are never docked in the same place", "[SidebarSections]")
{
    const Arrangement all = arranged({Printer}, {Filaments}, {Process});
    Placements        places{docked(Side::Left), docked(Side::Left), docked(Side::Left)};
    separate(all, places);
    CHECK(places[0] == docked(Side::Left));
    CHECK(places[1] == docked(Side::Left, 1));
    CHECK(places[2] == docked(Side::Left, 2));

    places = {docked(Side::Left), docked(Side::Right), docked(Side::Left, 0, 1)};
    const Placements apart = places;
    separate(all, places);
    CHECK(places == apart);

    // A floating or an empty column takes no place.
    places = {docked(Side::Left), in_window({10, 10, 400, 500}), docked(Side::Left)};
    separate(arranged({Printer, Process}, {Filaments}), places);
    CHECK(places[2] == docked(Side::Left));
}

TEST_CASE("The collapse button is at a docked column", "[SidebarSections]")
{
    const Arrangement all = arranged({Printer}, {Filaments}, {Process});
    const Placement   window = in_window({10, 10, 400, 500});
    CHECK(main_side(Arrangement(), {docked(Side::Left), docked(Side::Right), docked(Side::Right)}) == Side::Left);
    CHECK(main_side(Arrangement(), {window, docked(Side::Right), docked(Side::Right)}) == std::nullopt);
    CHECK(main_side(all, {docked(Side::Right), docked(Side::Left), window}) == Side::Right);
    CHECK(main_side(all, {window, window, docked(Side::Right)}) == Side::Right);
    CHECK(main_side(all, {window, window, window}) == std::nullopt);
}

TEST_CASE("The sections are saved and loaded", "[SidebarSections]")
{
    Placements places;
    places[0] = docked(Side::Right, 3, 1, 777);

    SECTION("Nothing is saved for the sidebar as shipped")
    {
        CHECK(save(Arrangement(), places).empty());
        Arrangement a = arranged({Printer}, {Filaments}, {Process});
        CHECK_FALSE(load("", a, places));
        CHECK(a.is_default());
    }
    SECTION("Round trip")
    {
        const Arrangement saved = arranged({Process, Printer}, {}, {Filaments});
        places[2]               = in_window({-1500, 40, 420, 310});
        places[2].side          = Side::Right;
        places[2].layer         = 2;
        places[2].width         = 455;
        Arrangement a;
        Placements  loaded;
        loaded[0] = docked(Side::Left, 0, 0, 500);
        CHECK(load(save(saved, places), a, loaded));
        CHECK(a == saved);
        CHECK(loaded[2] == places[2]);
        // The sidebar's own place is not in there.
        CHECK(loaded[0] == docked(Side::Left, 0, 0, 500));
    }
    SECTION("Damaged or from a later version: the sidebar as shipped")
    {
        for (const char *text : {"{", "[]", "42", "\"x\"", "{}", "{\"version\":1}", "{\"version\":2,\"columns\":[]}",
                                 "{\"version\":\"1\",\"columns\":[]}", "{\"version\":1,\"columns\":{}}"}) {
            CAPTURE(text);
            Arrangement a = arranged({Printer}, {Filaments}, {Process});
            CHECK_FALSE(load(text, a, places));
            CHECK(a.is_default());
        }
        CHECK(places[0] == docked(Side::Right, 3, 1, 777));
    }
    SECTION("Partly damaged: what can be read, and every section somewhere")
    {
        const std::string text = R"({"version":1,"columns":[7,{"sections":["process","filaments","spools",3],"side":"top","layer":-4,"width":1e99,
                       "window":["a",5,-3]},{"sections":"printer"}]})";
        const std::string empty = "{\"version\":1,\"columns\":[]}";
        Arrangement       a;
        CHECK(load(text, a, places));
        check_columns(a, {Printer}, {Process, Filaments});
        CHECK(places[1] == docked(Side::Left, 0, 0, 20000));
        CHECK(load(empty, a, places));
        CHECK(a.is_default());
    }
}

TEST_CASE("The layout string for versions without sections", "[SidebarSections]")
{
    // As wxAUI 3.1.5 writes them.
    const std::string sidebar  = "name=sidebar;caption=;state=2099196;dir=4;layer=0;row=0;pos=0;prop=100000;bestw=420;besth=900;minw=-1;minh=-1;"
                                 "maxw=-1;maxh=-1;floatx=-1;floaty=-1;floatw=-1;floath=-1|";
    const std::string uv       = "name=uv_editor;caption=UV Editor;state=2099198;dir=2;layer=0;row=0;pos=0;prop=100000;bestw=400;besth=400;"
                                 "minw=-1;minh=-1;maxw=-1;maxh=-1;floatx=-1;floaty=-1;floatw=-1;floath=-1|";
    const std::string main     = "name=main;caption=;state=768;dir=5;layer=0;row=0;pos=0;prop=100000;bestw=20;besth=20;minw=-1;minh=-1;"
                                 "maxw=-1;maxh=-1;floatx=-1;floaty=-1;floatw=-1;floath=-1|";
    const std::string second   = "name=sidebar_2;caption=Printer\\|Filaments\\;;state=2099196;dir=4;layer=1;row=0;pos=0;prop=100000;bestw=430;"
                                 "besth=900;minw=-1;minh=-1;maxw=-1;maxh=-1;floatx=-1;floaty=-1;floatw=-1;floath=-1|";
    const std::string third    = "name=sidebar_3;caption=Process;state=2099197;dir=2;layer=0;row=0;pos=0;prop=100000;bestw=430;besth=900;"
                                 "minw=-1;minh=-1;maxw=-1;maxh=-1;floatx=50;floaty=60;floatw=430;floath=700|";
    const std::vector<std::string> added{"sidebar_2", "sidebar_3"};

    const std::string old = "layout2|" + sidebar + uv + main + "dock_size(5,0,0)=22|dock_size(4,0,0)=425|";
    CHECK(without_panes(old, added) == old);
    CHECK(without_panes("layout2|" + sidebar + second + third + uv + main +
                            "dock_size(5,0,0)=22|dock_size(4,0,0)=425|dock_size(4,1,0)=435|",
                        added) == old);
    // A dock the UV editor is in as well stays.
    CHECK(without_panes("layout2|" + sidebar + second + third + uv + main + "dock_size(2,0,0)=405|", added) ==
          "layout2|" + sidebar + uv + main + "dock_size(2,0,0)=405|");
    CHECK(without_panes("", added).empty());
    CHECK(without_panes("garbage", added) == "garbage");
}

TEST_CASE("A column without the Process section scrolls in a short window", "[SidebarSections]")
{
    CHECK(max_scroll(false, 600, 400) == 200);
    CHECK(max_scroll(false, 400, 600) == 0);
    CHECK(max_scroll(true, 600, 400) == 0);
}
