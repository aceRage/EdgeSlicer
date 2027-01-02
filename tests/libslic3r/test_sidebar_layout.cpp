// The Prepare sidebar's shared sizes (SidebarLayout.hpp): rows that follow the text size, and the filament colours in the
// folded Filaments title.

#include <catch2/catch.hpp>

#include "libslic3r/PrinterSectionLayout.hpp"
#include "libslic3r/SidebarLayout.hpp"

using namespace Slic3r::SidebarLayout;

TEST_CASE("Sidebar rows are as high as their text needs", "[SidebarLayout]")
{
    CHECK(row_height(18, ROW_TEXT_PAD, ROW_MIN_H) == ROW_H); // 14 px font at 100 %
    CHECK(row_height(14, ROW_TEXT_PAD, ROW_MIN_H) == ROW_MIN_H);
    CHECK(row_height(10, ROW_TEXT_PAD, ROW_MIN_H) == ROW_MIN_H);
    CHECK(row_height(22, ROW_TEXT_PAD, ROW_MIN_H) == 30);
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

TEST_CASE("The filament list has one or two columns", "[SidebarLayout]")
{
    for (const int percent : {80, 100, 120, 150, 200}) {
        DYNAMIC_SECTION("at " << percent << " %")
        {
            const int em = percent / 10, shipped = COLUMN_EM * em;
            // Without and with a toolhead button, and wider than any sidebar.
            for (const int need : {36 * em, 48 * em, 90 * em}) {
                CHECK(list_columns(0, 1, 90 * em, need, shipped, em) == 1);
                CHECK(list_columns(1, 2, 90 * em, need, shipped, em) == 1);
                // The sidebar as it comes, from the start and after a narrower one.
                CHECK(list_columns(2, 1, shipped, need, shipped, em) == 2);
                CHECK(list_columns(16, 2, shipped, need, shipped, em) == 2);
                CHECK(list_columns(2, 2, 24 * em, need, shipped, em) == 1);

                // Narrower and wider again: it changes once each way, and not at the same width.
                int columns = 2, to_one = 0, to_two = 0, changes = 0;
                for (int width = 60 * em; width > 20 * em; --width)
                    if (const int next = list_columns(8, columns, width, need, shipped, em); next != columns) {
                        columns = next;
                        to_one  = width;
                        ++changes;
                    }
                for (int width = 20 * em; width < 60 * em; ++width)
                    if (const int next = list_columns(8, columns, width, need, shipped, em); next != columns) {
                        columns = next;
                        to_two  = width;
                        ++changes;
                    }
                CHECK(changes == 2);
                CHECK(columns == 2);
                CHECK(to_two == to_one + 1 + em);
                CHECK(to_two <= shipped);
            }
        }
    }
    CHECK(list_rows(0, 2) == 0);
    CHECK(list_rows(1, 2) == 1);
    CHECK(list_rows(5, 2) == 3);
    CHECK(list_rows(5, 1) == 5);
    CHECK(list_rows(16, 2) == 8);
}

TEST_CASE("The least important parts of a title go first", "[SidebarLayout]")
{
    const std::vector<int> widths{22, 20, 50};
    CHECK(parts_shown(widths, -5) == 0);
    CHECK(parts_shown(widths, 21) == 0);
    CHECK(parts_shown(widths, 22) == 1);
    CHECK(parts_shown(widths, 91) == 2);
    CHECK(parts_shown(widths, 92) == 3);
    CHECK(parts_shown({}, 10) == 0);
}

TEST_CASE("The label column of the settings gives way first", "[SidebarLayout]")
{
    CHECK(label_width(500, 180, 200, 90) == 200);
    CHECK(label_width(380, 180, 200, 90) == 200);
    CHECK(label_width(379, 180, 200, 90) == 199);
    CHECK(label_width(270, 180, 200, 90) == 90);
    CHECK(label_width(100, 180, 200, 90) == 90);
    CHECK(label_width(100, 180, 0, 90) == 0); // a page without labels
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
