// The Prepare sidebar's shared sizes (SidebarLayout.hpp): rows that follow the text size, title buttons that become icons where
// the room runs out, and the filament colours in the folded Filaments title.

#include <catch2/catch.hpp>

#include "libslic3r/PrinterSectionLayout.hpp"
#include "libslic3r/SidebarLayout.hpp"

#include <vector>

using namespace Slic3r::SidebarLayout;

TEST_CASE("Sidebar rows are as high as their text needs", "[SidebarLayout]")
{
    CHECK(row_height(19, ROW_TEXT_PAD, ROW_MIN_H) == ROW_H); // 14 px font at 100 %
    CHECK(row_height(15, ROW_TEXT_PAD, ROW_MIN_H) == ROW_MIN_H);
    CHECK(row_height(10, ROW_TEXT_PAD, ROW_MIN_H) == ROW_MIN_H);
    CHECK(row_height(23, ROW_TEXT_PAD, ROW_MIN_H) == 30);
    // An icon button and a small text button fit in every row.
    CHECK(ICON_BTN <= ROW_MIN_H);
    CHECK(TEXT_BTN_H <= ROW_MIN_H);
    CHECK(SWATCH <= ROW_MIN_H);
}

TEST_CASE("The Printer section uses the sidebar's shared sizes", "[SidebarLayout]")
{
    CHECK(Slic3r::PrinterSection::TITLE_H == ROW_H);
    CHECK(Slic3r::PrinterSection::CONTROL_H == ROW_H);
    CHECK(Slic3r::PrinterSection::SIDE_MARGIN == SIDE_MARGIN);
    CHECK(Slic3r::PrinterSection::ROW_GAP == ROW_GAP);
}

TEST_CASE("Title buttons become icons where the room runs out, the last one first", "[SidebarLayout]")
{
    const std::vector<ButtonWidths> buttons{ { 100, 22 }, { 120, 22 } };
    CHECK(buttons_with_text(buttons, 220) == std::vector<bool>{ true, true });
    CHECK(buttons_with_text(buttons, 219) == std::vector<bool>{ true, false });
    CHECK(buttons_with_text(buttons, 122) == std::vector<bool>{ true, false });
    CHECK(buttons_with_text(buttons, 121) == std::vector<bool>{ false, false });
    CHECK(buttons_with_text(buttons, 0) == std::vector<bool>{ false, false });
    CHECK(buttons_with_text({}, 0).empty());
}

TEST_CASE("Swatches that do not fit are counted", "[SidebarLayout]")
{
    CHECK(swatches_shown(0, 100, 20, 2, 20) == 0);
    CHECK(swatches_shown(4, 86, 20, 2, 20) == 4); // 4 x 20 + 3 x 2
    CHECK(swatches_shown(4, 85, 20, 2, 20) == 2); // "+2" beside them
    CHECK(swatches_shown(16, 200, 20, 2, 24) == 8);
    CHECK(swatches_shown(4, 10, 20, 2, 20) == 0);
    for (int width = 0; width < 400; ++width) {
        const int shown = swatches_shown(16, width, 20, 2, 24);
        CHECK((shown == 16 || shown == 0 || shown * 22 + 24 <= width));
    }
}
