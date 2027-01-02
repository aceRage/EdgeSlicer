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

Drop joins(size_t into, size_t index)
{
    Drop drop{Drop::Kind::Join};
    drop.into  = into;
    drop.index = index;
    return drop;
}

Drop docks(Side side, size_t outside, bool bottom = false)
{
    Drop drop{Drop::Kind::Column, side, outside};
    drop.bottom = bottom;
    return drop;
}

Placement at_bottom(Placement place)
{
    place.bottom = true;
    return place;
}

// A main window of 2000 x 1000 at (100, 50). Sections are 100 (Printer) and 200 high, the Process section takes the rest; a
// column has a grip of 10.
Scene scene_of(const Arrangement &a, const Placements &places, bool compact = false)
{
    Scene scene;
    scene.compact     = compact;
    scene.heights     = {100, 200, 0};
    scene.frame       = 12; // the grip and a border of 2
    scene.area        = {100, 50, 2000, 1000};
    scene.width       = 400;
    scene.sash        = 5;
    scene.column_edge = 10;
    scene.view_edge   = 24;
    scene.bar         = 6;
    scene.columns     = column_rects(a, places, scene);
    scene.view        = scene.area;
    for (size_t i = 0; i < COUNT; ++i) {
        if (a.column(i).empty())
            continue;
        if (places[i].floating)
            scene.columns[i] = places[i].window;
        else if (!compact || !is_compact(a, places, i)) {
            scene.view.w -= scene.columns[i].w + scene.sash;
            if (places[i].side == Side::Left)
                scene.view.x += scene.columns[i].w + scene.sash;
        }
        const Rect &column = scene.columns[i];
        int         y      = column.y + 10;
        for (const Section section : a.column(i)) {
            const int h                       = section == Printer ? 100 : section == Filaments ? 200 : column.y + column.h - y;
            scene.sections[size_t(section)] = {column.x, y, column.w, h};
            y += h;
        }
    }
    return scene;
}

} // namespace

namespace Slic3r {
namespace SidebarSections {
std::ostream &operator<<(std::ostream &os, const Drop &d)
{
    static const char *const kinds[] = {"none", "window", "column", "join"};
    return os << kinds[size_t(d.kind)] << " side " << size_t(d.side) << " outside " << d.outside << " into " << d.into << " index " << d.index
              << (d.bottom ? " bottom" : "");
}
} // namespace SidebarSections
} // namespace Slic3r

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
        CHECK(a.to_column(Filaments, 0) == 0);
        check_columns(a, {Printer, Filaments}, {}, {Process});
        // A free column between two used ones is taken again.
        CHECK(a.own_column(Printer) == 1);
        check_columns(a, {Filaments}, {Printer}, {Process});
        // Back at its usual place, above what usually stands below it.
        CHECK(a.to_column(Printer, 0) == 0);
        CHECK(a.to_column(Process, 0) == 0);
        CHECK(a.is_default());
    }
    SECTION("Back between the other two")
    {
        a.to_column(Filaments, 0);
        CHECK(a.is_default());
        CHECK(a.to_column(Filaments, 0) == 0);
        CHECK(a.is_default());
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
    a.to_column(Filaments, 0);
    check_columns(a, {Process, Printer, Filaments});
}

TEST_CASE("Sections dropped on another column join it", "[SidebarSections]")
{
    SECTION("Onto the sidebar, which stays where it is")
    {
        Arrangement a = arranged({Printer, Process}, {Filaments});
        CHECK(a.insert({Filaments}, 0, 0) == 0);
        check_columns(a, {Filaments, Printer, Process});
        a = arranged({Printer, Process}, {Filaments});
        CHECK(a.insert({Filaments}, 0, 1) == 0);
        CHECK(a.is_default());
        a = arranged({Printer, Process}, {Filaments});
        CHECK(a.insert({Filaments}, 0, 99) == 0);
        check_columns(a, {Printer, Process, Filaments});
    }
    SECTION("The sidebar onto another column: the sidebar is there now")
    {
        Arrangement a = arranged({Printer, Process}, {Filaments});
        CHECK(a.insert({Printer, Process}, 1, 0) == 1);
        check_columns(a, {Printer, Process, Filaments});
    }
    SECTION("With a third column, the one with the first section becomes the sidebar")
    {
        Arrangement a = arranged({Process}, {Filaments}, {Printer});
        CHECK(a.insert({Process}, 1, 1) == 2);
        check_columns(a, {Printer}, {Filaments, Process}, {});
        CHECK(a.insert({Filaments, Process}, 0, 1) == 0);
        CHECK(a.is_default());
    }
    SECTION("Within its own column the place is counted before it leaves")
    {
        Arrangement a;
        CHECK(a.insert({Printer}, 0, 2) == 0);
        check_columns(a, {Filaments, Printer, Process});
        CHECK(a.insert({Process}, 0, 0) == 0);
        check_columns(a, {Process, Filaments, Printer});
        CHECK(a.insert({Process}, 0, 3) == 0);
        check_columns(a, {Filaments, Printer, Process});
    }
    SECTION("Nothing to join")
    {
        Arrangement a;
        CHECK(a.insert({}, 0, 0) == 0);
        CHECK(a.insert({Printer}, 5, 0) == 0);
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

TEST_CASE("The sidebar is a docked column while there is one", "[SidebarSections]")
{
    const Arrangement all    = arranged({Printer}, {Filaments}, {Process});
    const Placement   window = in_window({10, 10, 400, 500});
    CHECK(main_column(Arrangement(), {docked(Side::Left), docked(Side::Right), docked(Side::Right)}) == 0);
    CHECK(main_column(Arrangement(), {window, docked(Side::Right), docked(Side::Right)}) == std::nullopt);
    CHECK(main_column(all, {docked(Side::Right), docked(Side::Left), window}) == 0);
    CHECK(main_column(all, {window, window, docked(Side::Right)}) == 2);
    CHECK(main_column(all, {window, window, window}) == std::nullopt);
}

TEST_CASE("The moves of the title menu", "[SidebarSections]")
{
    const Rect  at{100, 200, 420, 300};
    Arrangement a;
    Placements  places{docked(Side::Left, 0, 0, 500)};

    CHECK(can_move(a, places, Printer, Move::Window));
    CHECK_FALSE(can_move(a, places, Printer, Move::Back));
    CHECK_FALSE(can_move(a, places, Printer, Move::Up));
    CHECK_FALSE(apply_move(a, places, Process, Move::Back));

    SECTION("A window and back")
    {
        CHECK(apply_move(a, places, Filaments, Move::Window, at));
        check_columns(a, {Printer, Process}, {Filaments});
        CHECK(places[1].floating);
        CHECK(places[1].window == at);
        CHECK(places[1].width == 500);
        CHECK(places[0] == docked(Side::Left, 0, 0, 500));
        CHECK_FALSE(can_move(a, places, Filaments, Move::Window));
        CHECK(apply_move(a, places, Filaments, Move::Back));
        CHECK(a.is_default());
        CHECK(places[0] == docked(Side::Left, 0, 0, 500));
    }
    SECTION("Columns at the window's edges, outside of the others")
    {
        CHECK(apply_move(a, places, Printer, Move::LeftColumn));
        CHECK(places[1] == docked(Side::Left, 1, 0, 500));
        CHECK_FALSE(can_move(a, places, Printer, Move::LeftColumn));
        CHECK(apply_move(a, places, Process, Move::RightColumn));
        CHECK(places[2] == docked(Side::Right, 2, 0, 500));
        check_columns(a, {Filaments}, {Printer}, {Process});
        // The last one left in the sidebar changes sides with it.
        CHECK(apply_move(a, places, Filaments, Move::RightColumn));
        CHECK(places[0].side == Side::Right);
        CHECK(places[0].layer == 3);
        check_columns(a, {Filaments}, {Printer}, {Process});
    }
    SECTION("Every section in a window: closing them makes one sidebar again")
    {
        CHECK(apply_move(a, places, Printer, Move::Window, at));
        CHECK(apply_move(a, places, Filaments, Move::Window, at));
        CHECK(apply_move(a, places, Process, Move::Window, at));
        check_columns(a, {Process}, {Printer}, {Filaments});
        CHECK(main_column(a, places) == std::nullopt);

        close_window(a, places, 1);
        CHECK_FALSE(places[1].floating);
        close_window(a, places, 0);
        // The sidebar is where Printer docked.
        check_columns(a, {Printer, Process}, {}, {Filaments});
        CHECK_FALSE(places[0].floating);
        close_window(a, places, 2);
        CHECK(a.is_default());
        CHECK_FALSE(places[0].floating);
    }
    SECTION("A column that lost its sections keeps no window for the next one")
    {
        for (const Section section : ALL)
            for (const bool close : {false, true}) {
                INFO(name(section) << (close ? ", closed" : ", moved back"));
                CHECK(apply_move(a, places, section, Move::Window, at));
                CHECK(places[1].floating);
                if (close)
                    close_window(a, places, 1);
                else
                    CHECK(apply_move(a, places, section, Move::Back, at));
                CHECK(a.is_default());
                CHECK_FALSE(places[1].floating);
            }
        CHECK(apply_move(a, places, Filaments, Move::Window, at));
        CHECK(apply_drop(a, places, {0, {}}, joins(1, 0), {}, false));
        CHECK(a.column(1).empty());
        CHECK_FALSE(places[1].floating);
    }
    SECTION("Closing the window of the whole sidebar docks it")
    {
        places[0].floating = true;
        close_window(a, places, 0);
        CHECK(a.is_default());
        CHECK_FALSE(places[0].floating);
    }
    SECTION("Closing a docked or an empty column does nothing")
    {
        close_window(a, places, 0);
        close_window(a, places, 1);
        close_window(a, places, 7);
        CHECK(a.is_default());
    }
    SECTION("The sidebar dropped on a floating column is that window")
    {
        CHECK(apply_move(a, places, Filaments, Move::Window, at));
        CHECK(apply_drop(a, places, {0, {}}, joins(1, 0), {}, false));
        check_columns(a, {Printer, Process, Filaments});
        CHECK(places[0].floating);
        CHECK(places[0].window == at);
    }
    SECTION("Whatever the moves, every section is in one column and the first is not empty")
    {
        unsigned int seed = 12345;
        for (int step = 0; step < 2000; ++step) {
            seed = seed * 1103515245u + 12345u;
            const unsigned int r = seed >> 16;
            if (r % 7 == 6)
                close_window(a, places, r / 7 % COUNT);
            else
                apply_move(a, places, ALL[r / 7 % COUNT], MOVES[r % 7], at);
            size_t held = 0;
            for (size_t i = 0; i < COUNT; ++i)
                held += a.column(i).size();
            REQUIRE(held == COUNT);
            REQUIRE_FALSE(a.column(0).empty());
            for (size_t i = 0; i < COUNT; ++i) {
                const bool empty_window = a.column(i).empty() && places[i].floating;
                REQUIRE_FALSE(empty_window);
            }
            Arrangement loaded;
            Placements  loaded_places = places;
            load(save(a, places), loaded, loaded_places);
            REQUIRE(loaded == a);
        }
    }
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

TEST_CASE("Where a dragged section lands", "[SidebarSections]")
{
    const Rect window{900, 500, 420, 240};
    Arrangement a;
    Placements  places;
    places[0]                = docked(Side::Left, 0, 0, 400);
    const Dragged printer{0, Printer}, sidebar{0, {}};

    SECTION("Out of the sidebar")
    {
        const Scene scene = scene_of(a, places);
        // Over the 3D view: a window; at its edges a column.
        CHECK(drop_at(a, places, printer, 1000, 500, true, scene) == Drop{Drop::Kind::Window});
        CHECK(drop_at(a, places, printer, 2099, 500, true, scene) == docks(Side::Right, 0));
        CHECK(drop_at(a, places, printer, 2075, 500, true, scene) == Drop{Drop::Kind::Window});
        CHECK(drop_at(a, places, printer, 510, 500, true, scene) == docks(Side::Left, 1));
        // Off the main window, and with Ctrl or Alt.
        CHECK(drop_at(a, places, printer, 5000, 500, true, scene) == Drop{Drop::Kind::Window});
        CHECK(drop_at(a, places, printer, 2099, 500, false, scene) == Drop{Drop::Kind::Window});
        CHECK(drop_at(a, places, printer, 300, 400, false, scene) == Drop{Drop::Kind::Window});
        // The sides of the sidebar.
        CHECK(drop_at(a, places, printer, 105, 500, true, scene) == docks(Side::Left, 0));
        CHECK(drop_at(a, places, printer, 495, 500, true, scene) == docks(Side::Left, 1));
    }
    SECTION("Within its column")
    {
        const Scene scene = scene_of(a, places);
        CHECK(drop_at(a, places, printer, 300, 65, true, scene) == Drop{});
        CHECK(drop_at(a, places, printer, 300, 200, true, scene) == Drop{});        // upper half of the next one: where it is
        CHECK(drop_at(a, places, printer, 300, 300, true, scene) == joins(0, 2));   // its lower half
        CHECK(drop_at(a, places, printer, 300, 1000, true, scene) == joins(0, 3));
        CHECK(drop_at(a, places, {0, Process}, 300, 65, true, scene) == joins(0, 0));
        CHECK(drop_hint(a, places, printer, joins(0, 2), window, scene) == Rect{100, 357, 400, 6});
        CHECK(drop_hint(a, places, printer, joins(0, 3), window, scene) == Rect{100, 1044, 400, 6}); // not below the window
        CHECK(apply_drop(a, places, printer, joins(0, 2), window, false));
        check_columns(a, {Filaments, Printer, Process});
    }
    SECTION("The whole sidebar")
    {
        const Scene scene = scene_of(a, places);
        CHECK(drop_at(a, places, sidebar, 300, 500, true, scene) == Drop{});
        CHECK(drop_at(a, places, sidebar, 300, 500, false, scene) == Drop{Drop::Kind::Window});
        CHECK(drop_at(a, places, sidebar, 2090, 500, true, scene) == docks(Side::Right, 0));
        CHECK(drop_hint(a, places, sidebar, docks(Side::Right, 0), window, scene) == Rect{1700, 50, 400, 1000});
        CHECK(apply_drop(a, places, sidebar, docks(Side::Right, 0), window, false));
        CHECK(a.is_default());
        CHECK(places[0] == docked(Side::Right, 1, 0, 400));
    }
    SECTION("A window is taken along, and its column is not in its own way")
    {
        REQUIRE(apply_drop(a, places, printer, Drop{Drop::Kind::Window}, window, false));
        check_columns(a, {Filaments, Process}, {Printer});
        CHECK(places[1].floating);
        CHECK(places[1].window == window);
        const Scene   scene = scene_of(a, places);
        const Dragged floating{1, Printer};
        CHECK(drop_at(a, places, floating, 950, 510, true, scene) == Drop{Drop::Kind::Window});
        CHECK(drop_at(a, places, floating, 300, 100, true, scene) == joins(0, 0));
        // Dragged by its title bar it is always under the pointer: what lies below it counts.
        for (const Dragged &what : {floating, Dragged{1, {}}}) {
            CAPTURE(what.section.has_value());
            places[1].window = {1690, 480, 420, 240};
            CHECK(drop_at(a, places, what, 2099, 500, true, scene_of(a, places)) == docks(Side::Right, 0));
            CHECK(drop_at(a, places, what, 2099, 500, false, scene_of(a, places)) == Drop{Drop::Kind::Window});
            CHECK(drop_at(a, places, what, 1800, 500, true, scene_of(a, places)) == Drop{Drop::Kind::Window});
            places[1].window = {250, 90, 420, 240};
            CHECK(drop_at(a, places, what, 300, 100, true, scene_of(a, places)) == joins(0, 0));
        }
        // Over a window the docked column below it does not count.
        places[1].window = {90, 60, 420, 240};
        const Scene over = scene_of(a, places);
        CHECK(drop_at(a, places, {0, Filaments}, 300, 250, true, over) == joins(1, 1));
        CHECK(drop_at(a, places, {0, Filaments}, 300, 62, true, over) == joins(1, 0));
        CHECK(apply_drop(a, places, {0, Filaments}, joins(1, 0), window, false));
        check_columns(a, {Process}, {Filaments, Printer});
    }
    SECTION("Nothing changes: no")
    {
        CHECK_FALSE(apply_drop(a, places, printer, Drop{}, window, false));
        CHECK_FALSE(apply_drop(a, places, {2, {}}, docks(Side::Left, 0), window, false)); // empty
        CHECK_FALSE(apply_drop(a, places, printer, joins(2, 0), window, false));          // empty
        CHECK_FALSE(apply_drop(a, places, {1, Printer}, docks(Side::Left, 0), window, false));
        CHECK(a.is_default());
    }
}

TEST_CASE("A dragged column lands between the others", "[SidebarSections]")
{
    Arrangement a = arranged({Printer}, {Filaments}, {Process});
    Placements  places;
    places[0] = docked(Side::Left, 1, 0, 300);
    places[1] = docked(Side::Left, 2, 0, 400);
    places[2] = docked(Side::Left, 2, 1, 500);
    CHECK(docked_columns(a, places, Side::Left, false) == std::vector<size_t>{1, 2, 0});
    CHECK(docked_columns(a, places, Side::Right, false).empty());

    const Scene scene = scene_of(a, places);
    CHECK(scene.columns[1] == Rect{100, 50, 400, 1000});
    CHECK(scene.columns[2] == Rect{505, 50, 500, 1000});
    CHECK(scene.columns[0] == Rect{1010, 50, 300, 1000});

    SECTION("The hint is where the column is afterwards")
    {
        const Dragged moved{0, Printer};
        for (const int x : {101, 499, 506, 1004, 2099}) {
            INFO("dropped at " << x);
            Arrangement arranged_now = a;
            Placements  placed       = places;
            const Drop  drop         = drop_at(a, places, moved, x, 500, true, scene);
            CHECK(drop.kind == Drop::Kind::Column);
            const Rect hint = drop_hint(a, places, moved, drop, {}, scene);
            apply_drop(arranged_now, placed, moved, drop, {}, false);
            CHECK(hint == column_rects(arranged_now, placed, scene)[0]);
            CHECK(hint.w == 300);
        }
        CHECK(drop_hint(a, places, moved, docks(Side::Left, 0), {}, scene).x == 100);
        CHECK(drop_hint(a, places, moved, docks(Side::Left, 1), {}, scene).x == 505);
        CHECK(drop_hint(a, places, moved, docks(Side::Right, 0), {}, scene).x == 1800);
    }
    SECTION("No layer is the UV editor's")
    {
        CHECK(apply_drop(a, places, {2, {}}, docks(Side::Left, 2), {}, false));
        CHECK(docked_columns(a, places, Side::Left, false) == std::vector<size_t>{1, 0, 2});
        CHECK(places[1].layer == 3);
        CHECK(places[0].layer == 2);
        CHECK(places[2].layer == 1);
    }
}

TEST_CASE("A press on a title folds or drags", "[SidebarSections]")
{
    TitlePress press;
    SECTION("A click, on the release")
    {
        press.press(10, 10);
        CHECK(press.pressed());
        CHECK_FALSE(press.move(14, 6, 4, 4));
        CHECK(press.release() == TitlePress::Released::Click);
        CHECK_FALSE(press.pressed());
    }
    SECTION("A drag does not fold, back at its start either")
    {
        press.press(10, 10);
        CHECK(press.move(10, 15, 4, 4));
        CHECK(press.move(10, 10, 4, 4));
        CHECK(press.release() == TitlePress::Released::Drop);
    }
    SECTION("A release alone is the end of a click that closed a list over the title")
    {
        CHECK(press.release() == TitlePress::Released::Nothing);
        CHECK_FALSE(press.move(100, 100, 4, 4));
        CHECK(press.release() == TitlePress::Released::Nothing);
    }
    SECTION("The mouse was taken away")
    {
        press.press(10, 10);
        CHECK(press.move(50, 10, 4, 4));
        press.cancel();
        CHECK_FALSE(press.dragging());
        CHECK(press.release() == TitlePress::Released::Nothing);
    }
}

TEST_CASE("A docked column without the Process section is as high as its sections", "[SidebarSections]")
{
    Arrangement a = arranged({Filaments, Process}, {Printer});
    Placements  places;
    places[0] = docked(Side::Left, 1, 0, 400);
    places[1] = docked(Side::Left, 2, 0, 300);
    CHECK_FALSE(is_compact(a, places, 0));
    CHECK(is_compact(a, places, 1));
    CHECK_FALSE(is_compact(a, places, 2)); // empty
    const Rect window{900, 500, 420, 240};

    SECTION("It lies over the view, beside the column with Process, whatever its layer")
    {
        const Scene scene = scene_of(a, places, true);
        CHECK(docked_columns(a, places, Side::Left, true) == std::vector<size_t>{0, 1});
        CHECK(docked_columns(a, places, Side::Left, false) == std::vector<size_t>{1, 0});
        CHECK(scene.columns[0] == Rect{100, 50, 400, 1000});
        CHECK(scene.columns[1] == Rect{505, 50, 300, 112});
        CHECK(scene.view == Rect{505, 50, 1595, 1000});
    }
    SECTION("With Process in it again it is a full column")
    {
        a = arranged({Filaments}, {Printer, Process});
        CHECK(is_compact(a, places, 0));
        CHECK_FALSE(is_compact(a, places, 1));
        const Scene scene = scene_of(a, places, true);
        CHECK(scene.columns[1] == Rect{100, 50, 300, 1000});
        CHECK(scene.columns[0] == Rect{405, 50, 400, 212});
    }
    SECTION("In a window it is not compact, and a high one stops at the end of the view")
    {
        places[1].floating = true;
        CHECK_FALSE(is_compact(a, places, 1));
        places[1].floating = false;
        Scene scene        = scene_of(a, places, true);
        scene.heights[0]   = 5000;
        CHECK(column_rects(a, places, scene)[1] == Rect{505, 50, 300, 1000});
        CHECK(compact_rects(a, places, {0, 0, 800, 600}, scene)[1] == Rect{0, 0, 300, 600});
        CHECK(compact_rects(a, places, {0, 0, 800, 600}, scene)[0] == Rect{});
    }
    SECTION("Three columns, two of them compact")
    {
        a         = arranged({Printer}, {Filaments}, {Process});
        places[0] = docked(Side::Right, 1, 0, 300);
        places[1] = docked(Side::Right, 2, 0, 400);
        places[2] = docked(Side::Right, 1, 1, 500);
        const Scene scene = scene_of(a, places, true);
        CHECK(scene.columns[2] == Rect{1600, 50, 500, 1000});
        CHECK(scene.columns[1] == Rect{1195, 50, 400, 212});
        CHECK(scene.columns[0] == Rect{890, 50, 300, 112});
        // Between the two, at the edge of the view below them, and over the free view.
        CHECK(drop_at(a, places, {0, {}}, 1590, 60, true, scene) == docks(Side::Right, 1));
        CHECK(drop_at(a, places, {0, {}}, 1196, 60, true, scene) == docks(Side::Right, 2));
        CHECK(drop_at(a, places, {0, {}}, 1590, 700, true, scene) == docks(Side::Right, 1, true));
        CHECK(drop_at(a, places, {0, {}}, 1400, 700, true, scene) == Drop{Drop::Kind::Window});
        CHECK(drop_at(a, places, {0, {}}, 1400, 250, true, scene) == joins(1, 1));
        CHECK(drop_hint(a, places, {0, {}}, docks(Side::Right, 1), window, scene) == Rect{1295, 50, 300, 112});
        // Process goes to the edge of the window wherever it is dropped.
        CHECK(drop_hint(a, places, {2, {}}, docks(Side::Right, 2), window, scene) == Rect{1600, 50, 500, 1000});
        CHECK(drop_hint(a, places, {2, {}}, docks(Side::Left, 0), window, scene) == Rect{100, 50, 500, 1000});
    }
    SECTION("The hint is where the column is afterwards, wherever it is dropped")
    {
        for (const Section section : ALL)
            for (int x = 101; x < 2100; x += 13)
                for (const int y : {55, 100, 140, 400, 900}) {
                    const Scene   scene = scene_of(a, places, true);
                    const Dragged what{a.column_of(section), section};
                    const Drop    drop = drop_at(a, places, what, x, y, true, scene);
                    if (drop.kind != Drop::Kind::Column)
                        continue;
                    INFO(name(section) << " at " << x << ", " << y << ": " << drop);
                    Arrangement after  = a;
                    Placements  placed = places;
                    apply_drop(after, placed, what, drop, window, true);
                    REQUIRE(drop_hint(a, places, what, drop, window, scene) == scene_of(after, placed, true).columns[after.column_of(section)]);
                }
    }
}

TEST_CASE("Compact columns wider than the view share it", "[SidebarSections]")
{
    const Arrangement a = arranged({Process}, {Printer}, {Filaments});
    Placements        places;
    places[1] = docked(Side::Left, 1, 0, 400);
    places[2] = docked(Side::Right, 1, 0, 200);
    Scene scene;
    scene.sash    = 4;
    scene.heights = {100, 50, 0};
    CHECK(compact_rects(a, places, {10, 0, 608, 600}, scene)[1] == Rect{10, 0, 400, 100});
    CHECK(compact_rects(a, places, {10, 0, 608, 600}, scene)[2] == Rect{418, 0, 200, 50});
    CHECK(compact_rects(a, places, {0, 0, 308, 600}, scene)[1] == Rect{0, 0, 200, 100});
    CHECK(compact_rects(a, places, {0, 0, 308, 600}, scene)[2] == Rect{208, 0, 100, 50});
    places[2].side = Side::Left;
    CHECK(compact_rects(a, places, {0, 0, 308, 600}, scene)[1].w == 200);
    CHECK(compact_rects(a, places, {0, 0, 308, 600}, scene)[2].w == 100);
    CHECK(compact_rects(a, places, {0, 0, 0, 0}, scene)[1].w == 0);
}

TEST_CASE("Compact columns get narrower down to what their sections need, and below that only when they must", "[SidebarSections]")
{
    const Arrangement a = arranged({Process}, {Printer}, {Filaments});
    Placements        places;
    places[1] = docked(Side::Left, 1, 0, 400);
    places[2] = docked(Side::Right, 1, 0, 300);
    Scene scene;
    scene.heights    = {100, 50, 0};
    scene.min_widths = {200, 260, 280};
    CHECK(min_width(a, 0, scene.min_widths) == 280);
    CHECK(min_width(arranged({Filaments, Printer}, {Process}), 0, scene.min_widths) == 260);
    const auto widths = [&](int view_w) {
        const std::array<Rect, COUNT> rects = compact_rects(a, places, {0, 0, view_w, 600}, scene);
        return std::array<int, 2>{rects[1].w, rects[2].w};
    };
    CHECK(widths(700) == std::array<int, 2>{400, 300});
    CHECK(widths(580) == std::array<int, 2>{300, 280});
    CHECK(widths(460) == std::array<int, 2>{200, 260});
    CHECK(widths(230) == std::array<int, 2>{100, 130});
    places[2].width = 120; // saved with smaller texts
    CHECK(widths(900) == std::array<int, 2>{400, 260});
}

TEST_CASE("A compact column is at the top or at the bottom of its side", "[SidebarSections]")
{
    Arrangement a = arranged({Process}, {Printer}, {Filaments});
    Placements  places;
    places[0] = docked(Side::Left, 1, 0, 400);
    places[1] = docked(Side::Right, 1, 0, 300);
    places[2] = at_bottom(docked(Side::Right, 2, 0, 350));
    const Rect window{900, 500, 420, 240};
    Scene      scene = scene_of(a, places, true);

    SECTION("Two at the two ends lie above each other")
    {
        CHECK(scene.columns[1] == Rect{1800, 50, 300, 112});
        CHECK(scene.columns[2] == Rect{1750, 838, 350, 212});
        // At the same end they stand side by side.
        places[1].bottom = true;
        CHECK(column_rects(a, places, scene)[2] == Rect{1750, 838, 350, 212});
        CHECK(column_rects(a, places, scene)[1] == Rect{1445, 938, 300, 112});
    }
    SECTION("Not high enough for both")
    {
        CHECK(compact_rects(a, places, {0, 0, 800, 305}, scene)[1] == Rect{500, 0, 300, 112});
        CHECK(compact_rects(a, places, {0, 0, 800, 305}, scene)[2] == Rect{450, 117, 350, 188});
        CHECK(compact_rects(a, places, {0, 0, 800, 105}, scene)[1] == Rect{500, 0, 300, 50});
        CHECK(compact_rects(a, places, {0, 0, 800, 105}, scene)[2] == Rect{450, 55, 350, 50});
        CHECK(compact_rects(a, places, {0, 0, 325, 600}, scene)[1].w == 300);
        CHECK(compact_rects(a, places, {0, 0, 325, 600}, scene)[2].w == 320);
    }
    SECTION("Dragged to the edge of the view: where the pointer is, or the end that is free")
    {
        places[1] = in_window(window);
        places[2] = in_window({600, 300, 420, 240});
        scene     = scene_of(a, places, true);
        CHECK(drop_at(a, places, {1, {}}, 2099, 549, true, scene) == docks(Side::Right, 0));
        CHECK(drop_at(a, places, {1, {}}, 2099, 550, true, scene) == docks(Side::Right, 0, true));
        CHECK(drop_at(a, places, {1, {}}, 510, 1000, true, scene) == docks(Side::Left, 1, true));
        CHECK(drop_at(a, places, {1, {}}, 2099, 1000, false, scene) == Drop{Drop::Kind::Window});
        // The Process section takes the whole side.
        CHECK(drop_at(a, places, {0, {}}, 2099, 1000, true, scene) == docks(Side::Right, 0));
        places[2] = docked(Side::Right, 1, 0, 350);
        scene     = scene_of(a, places, true);
        CHECK(drop_at(a, places, {1, {}}, 2099, 300, true, scene) == docks(Side::Right, 0, true));
        places[2].bottom = true;
        scene            = scene_of(a, places, true);
        CHECK(drop_at(a, places, {1, {}}, 2099, 800, true, scene) == docks(Side::Right, 0));
        // At its side: beside it.
        CHECK(drop_at(a, places, {1, {}}, 1751, 900, true, scene) == docks(Side::Right, 1, true));
        // Without compact columns there is no bottom.
        scene.compact = false;
        CHECK(drop_at(a, places, {1, {}}, 600, 1000, true, scene).bottom == false);
    }
    SECTION("Straight down and up again")
    {
        places[2] = in_window(window);
        scene     = scene_of(a, places, true);
        const Dragged printer{1, Printer};
        CHECK(drop_at(a, places, printer, 1900, 937, true, scene) == Drop{Drop::Kind::Window});
        CHECK(drop_at(a, places, printer, 1900, 938, true, scene) == docks(Side::Right, 0, true));
        CHECK(drop_at(a, places, printer, 1900, 938, false, scene) == Drop{Drop::Kind::Window});
        CHECK(drop_hint(a, places, printer, docks(Side::Right, 0, true), window, scene) == Rect{1800, 938, 300, 112});
        CHECK(apply_drop(a, places, printer, docks(Side::Right, 0, true), window, true));
        CHECK(places[1].bottom);
        scene = scene_of(a, places, true);
        CHECK(drop_at(a, places, printer, 1900, 161, true, scene) == docks(Side::Right, 0));
    }
    SECTION("In the menu")
    {
        CHECK(can_move(a, places, Printer, Move::Bottom));
        CHECK_FALSE(can_move(a, places, Printer, Move::Top));
        CHECK(can_move(a, places, Filaments, Move::Top));
        CHECK_FALSE(can_move(a, places, Process, Move::Top));
        CHECK_FALSE(can_move(a, places, Process, Move::Bottom));
        CHECK(apply_move(a, places, Filaments, Move::Top));
        CHECK_FALSE(places[2].bottom);
        // A new column beside another compact one goes to the end that is free.
        CHECK(apply_move(a, places, Printer, Move::LeftColumn));
        CHECK_FALSE(places[1].bottom);
        CHECK(apply_move(a, places, Printer, Move::RightColumn));
        CHECK(places[1].bottom);
    }
    SECTION("With Process, and in a window, it is no longer at the bottom")
    {
        Placements joined = places;
        Arrangement b     = a;
        CHECK(apply_drop(b, joined, {0, {}}, joins(2, 0), window, true));
        for (size_t i = 0; i < COUNT; ++i)
            CHECK_FALSE(joined[i].bottom);
        CHECK(apply_move(a, places, Filaments, Move::Window, window));
        CHECK_FALSE(places[2].bottom);
    }
}

TEST_CASE("The end of the view a column is at is saved", "[SidebarSections]")
{
    const Arrangement saved = arranged({Printer}, {Process}, {Filaments});
    Placements        places;
    places[0] = at_bottom(docked(Side::Right, 1, 0, 300));
    places[1] = docked(Side::Left, 1, 0, 400);
    places[2] = at_bottom(docked(Side::Left, 2, 0, 350));
    Arrangement a;
    Placements  loaded;
    REQUIRE(load(save(saved, places), a, loaded));
    CHECK(loaded[0].bottom);
    CHECK(loaded[1] == places[1]);
    CHECK(loaded[2] == places[2]);
    // Written before there was a bottom.
    const std::string old = R"({"version":1,"columns":[{"sections":["printer"]},{"sections":["process"],"side":"left","layer":1},)"
                            R"({"sections":["filaments"],"side":"left","layer":2,"width":350}]})";
    REQUIRE(load(old, a, loaded));
    for (size_t i = 0; i < COUNT; ++i)
        CHECK_FALSE(loaded[i].bottom);
    // Damaged, and on a column with Process.
    REQUIRE(load(R"({"version":1,"columns":[{"sections":["printer"],"bottom":7},{"sections":["process"],"bottom":true}]})", a, loaded));
    CHECK_FALSE(loaded[0].bottom);
    CHECK_FALSE(loaded[1].bottom);
}

TEST_CASE("Compact columns never cover each other and stay in the view", "[SidebarSections]")
{
    const auto apart = [](const Rect &a, const Rect &b) {
        return a.x + a.w <= b.x || b.x + b.w <= a.x || a.y + a.h <= b.y || b.y + b.h <= a.y;
    };
    bool ok = true;
    for (const Arrangement &a : {arranged({Process}, {Printer}, {Filaments}), arranged({Filaments}, {Process}, {Printer}),
                                 arranged({Process}, {Filaments, Printer})})
        for (int ends = 0; ends < 64; ++ends)
            for (const int view_w : {120, 400, 700, 1500})
                for (const int view_h : {90, 300, 320, 900}) {
                    Placements places;
                    for (size_t i = 0; i < COUNT; ++i) {
                        places[i]        = docked(ends >> i & 1 ? Side::Right : Side::Left, int(i) + 1, 0, i == 1 ? 420 : 300);
                        places[i].bottom = ends >> (i + 3) & 1;
                    }
                    separate(a, places);
                    Scene scene;
                    scene.sash       = 4;
                    scene.frame      = 12;
                    scene.heights    = {200, 180, 0};
                    scene.min_widths = {180, 220, 280};
                    const Rect                    view{10, 20, view_w, view_h};
                    const std::array<Rect, COUNT> rects = compact_rects(a, places, view, scene);
                    for (size_t i = 0; i < COUNT; ++i) {
                        const Rect &r = rects[i];
                        if (!is_compact(a, places, i)) {
                            ok = ok && r == Rect{};
                            continue;
                        }
                        ok = ok && r.w > 0 && r.h > 0 && r.x >= view.x && r.y >= view.y && r.x + r.w <= view.x + view.w && r.y + r.h <= view.y + view.h;
                        for (size_t j = 0; j < i; ++j)
                            ok = ok && (!is_compact(a, places, j) || apart(r, rects[j]));
                    }
                    // Columns that are never compact (Linux) do not know a bottom.
                    scene.area          = view;
                    Placements all_top = places;
                    for (Placement &place : all_top)
                        place.bottom = false;
                    ok = ok && column_rects(a, places, scene) == column_rects(a, all_top, scene);
                    INFO("ends " << ends << " view " << view_w << "x" << view_h);
                    REQUIRE(ok);
                }
}

TEST_CASE("The toolbars of the 3D view go below the compact columns when it is too narrow beside them", "[SidebarSections]")
{
    using Sides = std::array<std::vector<Covered>, 2>;
    const Sides none, left{{{{400, 0, 200}}, {}}}, both{{{{400, 0, 200}}, {{300, 0, 50}}}}, two{{{{400, 0, 200}, {800, 0, 50}}, {}}},
        high{{{{400, 0, 500}}, {}}};
    CHECK(toolbars_top(none, 1000, 600, 40, 2000) == 0);
    CHECK(toolbars_top(left, 1000, 600, 40, 600) == 0);
    CHECK(toolbars_top(left, 1000, 600, 40, 601) == 200);
    // Hardly more room below: they stay.
    CHECK(toolbars_top(left, 4000, 600, 40, 5000) == 0);
    CHECK(toolbars_top(both, 1000, 600, 40, 300) == 0);
    CHECK(toolbars_top(both, 1000, 600, 40, 500) == 50);
    CHECK(toolbars_top(both, 1000, 600, 40, 700) == 200);
    CHECK(toolbars_top(two, 800, 600, 40, 400) == 50);
    CHECK(toolbars_top(two, 800, 600, 40, 700) == 200);
    // Not near the lower edge.
    CHECK(toolbars_top(high, 1000, 600, 40, 900) == 0);
    CHECK(toolbars_top(high, 1000, 750, 40, 900) == 500);
    // A column at the bottom takes no room from them, unless they reach down to it.
    const Sides bottom{{{{400, 0, 200}, {300, 400, 600}}, {{500, 450, 600}}}};
    CHECK(covered_width(bottom[0], 0, 1000) == 400);
    CHECK(covered_width(bottom[0], 200, 400) == 0);
    CHECK(covered_width(bottom[0], 200, 401) == 300);
    CHECK(toolbars_top(bottom, 1000, 600, 40, 900) == 200);
    CHECK(toolbars_top(bottom, 1000, 600, 40, 600) == 0);
}

TEST_CASE("The panels of Preview end above the compact columns at the bottom when it is too narrow beside them", "[SidebarSections]")
{
    using Sides = std::array<std::vector<Covered>, 2>;
    const Sides none, bottom{{{{300, 400, 600}}, {{300, 450, 600}}}}, mixed{{{{300, 0, 200}, {300, 400, 600}}, {}}}, high{{{}, {{300, 150, 600}}}};
    CHECK(panels_bottom(none, 700, 600, 0, 560) == 600);
    CHECK(panels_bottom(bottom, 1200, 600, 0, 560) == 600);
    CHECK(panels_bottom(bottom, 900, 600, 0, 560) == 450);
    CHECK(panels_bottom(bottom, 700, 600, 0, 560) == 400);
    // No gain: a column at the top is in the way all the same, but for panels that start below it.
    CHECK(panels_bottom(mixed, 700, 600, 0, 560) == 600);
    CHECK(panels_bottom(mixed, 700, 600, 200, 560) == 400);
    // Not near the upper edge.
    CHECK(panels_bottom(high, 700, 600, 0, 560) == 600);
}

TEST_CASE("Preview's legend and slider go to the left edge when Process and every compact column are at the right", "[SidebarSections]")
{
    const auto docked = [](Side side) {
        Placement place;
        place.side = side;
        return place;
    };
    // Everything in one sidebar, at either side.
    Arrangement a;
    CHECK_FALSE(preview_panels_left(a, {docked(Side::Left)}));
    CHECK_FALSE(preview_panels_left(a, {docked(Side::Right)}));

    // Process in the sidebar, Printer and Filaments each in a column of their own.
    const size_t printer = a.own_column(Section::Printer), filaments = a.own_column(Section::Filaments), process = a.column_of(Section::Process);
    const auto   left_with = [&](Side process_side, Side printer_side, Side filaments_side) {
        Placements places;
        places[process].side   = process_side;
        places[printer].side   = printer_side;
        places[filaments].side = filaments_side;
        return preview_panels_left(a, places);
    };
    CHECK(left_with(Side::Right, Side::Right, Side::Right));
    CHECK_FALSE(left_with(Side::Right, Side::Left, Side::Left));
    CHECK_FALSE(left_with(Side::Right, Side::Left, Side::Right));
    CHECK_FALSE(left_with(Side::Left, Side::Right, Side::Right));
    CHECK_FALSE(left_with(Side::Left, Side::Left, Side::Left));

    Placements places;
    places.fill(docked(Side::Right));
    places[filaments].floating = true;
    CHECK(preview_panels_left(a, places));
    places[printer].floating = true;
    CHECK_FALSE(preview_panels_left(a, places));
    places[printer].floating = false;
    places[process].floating = true;
    CHECK_FALSE(preview_panels_left(a, places));
}

TEST_CASE("The free part of an edge of the view", "[SidebarSections]")
{
    using Sides = std::array<std::vector<Covered>, 2>;
    CHECK(free_edge(Sides{}, Side::Right, 1000, 800, 560) == Span{0, 800});
    // Between a column at the top and one at the bottom; not at the other edge, where there is room enough beside them.
    const Sides ends{{{}, {{400, 0, 170}, {410, 650, 800}}}};
    CHECK(free_edge(ends, Side::Right, 1000, 800, 560) == Span{170, 650});
    CHECK(free_edge(ends, Side::Left, 1000, 800, 560) == Span{0, 800});
    CHECK(free_edge(ends, Side::Left, 965, 800, 560) == Span{0, 650});
    CHECK(free_edge(ends, Side::Left, 900, 800, 560) == Span{170, 650});
    // Only one of them, and two beside each other.
    CHECK(free_edge(Sides{{{}, {{400, 0, 170}}}}, Side::Right, 1000, 800, 560) == Span{170, 800});
    CHECK(free_edge(Sides{{{}, {{400, 650, 800}}}}, Side::Right, 1000, 800, 560) == Span{0, 650});
    CHECK(free_edge(Sides{{{}, {{400, 0, 300}, {700, 0, 170}}}}, Side::Right, 1000, 800, 560) == Span{300, 800});
    // The view cube is below `bottom`, and a column can end or begin there.
    CHECK(free_edge(ends, Side::Right, 1000, 600, 560) == Span{170, 600});
    CHECK(free_edge(Sides{{{}, {{400, 0, 800}}}}, Side::Right, 1000, 600, 560).height() == 0);
}

TEST_CASE("Preview's legend and slider stay at the edge while there is room, without jumping at the limit", "[SidebarSections]")
{
    using Sides = std::array<std::vector<Covered>, 2>;
    const auto place = [](int gap, const PreviewPanels &now) {
        return preview_panels(Sides{{{}, {{400, 0, 200}, {400, 200 + gap, 1000}}}}, false, 1200, 870, 1000, 560, 320, 30, now);
    };
    PreviewPanels now{false, false, {}};
    now = place(319, now);
    CHECK_FALSE(now.fits);
    CHECK(now.span == Span{0, 1000});
    now = place(320, now);
    CHECK(now.fits);
    CHECK(now.span == Span{200, 520});
    now = place(290, now);
    CHECK(now.fits);
    now = place(289, now);
    CHECK_FALSE(now.fits);
    now = place(319, now);
    CHECK_FALSE(now.fits);
    // Room that was found at the other edge does not count.
    CHECK_FALSE(place(300, PreviewPanels{true, true, {}}).fits);

    // No columns: the whole height, as shipped.
    const PreviewPanels shipped = preview_panels({}, false, 700, 470, 600, 560, 320, 30, {});
    CHECK_FALSE(shipped.left);
    CHECK(shipped.fits);
    CHECK(shipped.span == Span{0, 600});
}

TEST_CASE("Preview's legend and slider at the left edge", "[SidebarSections]")
{
    using Sides = std::array<std::vector<Covered>, 2>;
    const Sides columns{{{}, {{400, 0, 160}, {400, 490, 650}}}};
    const auto  place = [&](int view_width, int left_bottom, const PreviewPanels &now) {
        return preview_panels(columns, true, view_width, left_bottom, 650, 560, 320, 30, now);
    };
    // Above the view cube, whatever the columns at the other edge take.
    PreviewPanels now = place(1200, 520, {});
    CHECK(now.left);
    CHECK(now.span == Span{0, 520});
    // A narrow view: the columns are in the way, and too little is left above the cube. Then between them at the right.
    now = place(750, 400, now);
    CHECK_FALSE(now.left);
    CHECK(now.fits);
    CHECK(now.span == Span{160, 490});
    // Without jumping: back when there is all the room, and away when more than the slack is missing.
    CHECK_FALSE(place(1200, 319, now).left);
    now = place(1200, 320, now);
    CHECK(now.left);
    now = place(1200, 290, now);
    CHECK(now.left);
    CHECK_FALSE(place(1200, 289, now).left);
    // No room at either edge: at the right beside the columns.
    now = preview_panels(Sides{{{}, {{400, 0, 300}, {400, 400, 650}}}}, true, 750, 400, 650, 560, 320, 30, {});
    CHECK_FALSE(now.left);
    CHECK_FALSE(now.fits);
}
