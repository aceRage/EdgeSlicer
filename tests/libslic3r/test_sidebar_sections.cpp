// The sections of the Prepare sidebar that move on their own (SidebarSections.hpp).

#include <catch2/catch.hpp>

#include "libslic3r/SidebarSections.hpp"

#include <ostream>
#include <vector>

using namespace Slic3r::SidebarSections;

namespace Slic3r {
namespace SidebarSections {
std::ostream &operator<<(std::ostream &os, const Rect &r) { return os << r.x << "," << r.y << " " << r.w << "x" << r.h; }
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
