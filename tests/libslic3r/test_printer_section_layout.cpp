// The Prepare sidebar's compact Printer section: the heights its rows add up to and the layout of the nozzle tiles
// (PrinterSectionLayout.hpp), and the folded nozzle section's summary line (NozzleStripModel.hpp).

#include <catch2/catch.hpp>

#include "libslic3r/NozzleStripModel.hpp"
#include "libslic3r/PrinterSectionLayout.hpp"

#include <set>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::PrinterSection;

namespace {

#define DOT " \xC2\xB7 "
#define TIMES " \xC3\x97 "

// The text sizes of the section's fonts at 100 % scale.
TileParts parts(int label_w, int size_w, int flow_w, size_t dots = 0)
{
    TileParts p;
    p.icon_w  = 12;
    p.icon_h  = TILE_ICON_H;
    p.label_w = label_w;
    p.label_h = 15;
    p.size_w  = size_w;
    p.size_h  = 19;
    p.flow_w  = flow_w;
    p.flow_h  = 15;
    p.dots_w  = dots_width(dots, TILE_DOT_D, TILE_DOT_GAP);
    return p;
}

NozzleStripTile tile(size_t extruder, int slot, const std::string &label, double diameter, NozzleVolumeType type = nvtStandard)
{
    NozzleStripTile t;
    t.extruder    = extruder;
    t.slot        = slot;
    t.label       = label;
    t.diameter    = diameter;
    t.volume_type = type;
    return t;
}

std::vector<NozzleStripTile> h2c(const std::vector<double> &rack, const std::vector<NozzleVolumeType> &types = {})
{
    std::vector<NozzleStripTile> out{ tile(0, 0, "L", 0.4) };
    for (size_t i = 0; i < rack.size(); ++i)
        out.push_back(tile(1, int(i) + 1, "R" + std::to_string(i + 1), rack[i], i < types.size() ? types[i] : nvtStandard));
    return out;
}

} // namespace

TEST_CASE("Printer section: a third or more shorter than before", "[PrinterSection][Height]")
{
    const TileSpacing spacing;
    const int         tile_h = tile_height(parts(15, 21, 18), spacing);
    CHECK(tile_h <= 54);
    // The heights measured at 100 % before the section was made compact, from its title to the next one.
    const int two_rows = 2 * tile_h + TILE_GAP;
    CHECK(section_height(tile_h, false, false) * 3 <= 290 * 2);    // U1, H2D, H2C: one row of tiles
    CHECK(section_height(two_rows, false, false) * 3 <= 388 * 2);  // H3C: two rows
    CHECK(section_height(CONTROL_H, false, false) * 3 <= 246 * 2); // one nozzle
    // Folded nozzles leave their line; the folded section only its title bar and the line under it.
    CHECK(section_height(tile_h, false, true) == section_height(tile_h, false, false) - tile_h);
    CHECK(section_height(tile_h, false, true) == section_height(two_rows, false, true));
    CHECK(section_height(tile_h, true, false) == TITLE_H + 1);
    CHECK(section_height(0, false, false) == section_height(tile_h, false, true) - NOZZLE_HEADER_H);
    // Everything that is clicked stays about 24 DIP or taller.
    for (int h : { TITLE_H, CARD_H, CONTROL_H, NOZZLE_HEADER_H, tile_h })
        CHECK(h >= 24);
    CHECK(CARD_COVER < CARD_H);
    CHECK(TITLE_COVER < TITLE_H);
}

TEST_CASE("Nozzle tile: as wide as its text needs", "[PrinterSection][Tiles]")
{
    const TileSpacing spacing;
    CHECK(tile_width(parts(15, 21, 18), spacing) == TILE_MIN_W);
    // "Std" with four filaments still fits the usual width, so placing filaments does not move the tiles.
    CHECK(tile_width(parts(15, 21, 18, 4), spacing) == TILE_MIN_W);
    CHECK(tile_width(parts(15, 21, 18, 16), spacing) == TILE_MIN_W);
    const TileParts wide = parts(24, 21, 42, 3);
    CHECK(tile_width(wide, spacing) >= wide.flow_w + wide.dots_w + 2 * TILE_PAD_X);
    CHECK(tile_width(parts(80, 21, 18), spacing) >= 12 + 80 + 2 * TILE_PAD_X);
    // A larger font grows the tile instead of overlapping its lines.
    TileParts big = parts(15, 21, 18);
    big.size_h    = 40;
    CHECK(tile_height(big, spacing) > tile_height(parts(15, 21, 18), spacing));
    CHECK(dots_width(0, 5, 1) == 0);
    CHECK(dots_width(1, 5, 1) == 5);
    CHECK(dots_width(9, 5, 1) == dots_width(4, 5, 1));
}

TEST_CASE("Nozzle tiles wrap instead of being clipped", "[PrinterSection][Tiles]")
{
    const TileSpacing       s;
    const std::vector<bool> h2c_dividers{ false, true, false, false, false, false, false };
    // The sidebar's usual width: the seven nozzles of an H2C in one row, a line after the left one.
    TileLayout one = layout_tiles(h2c_dividers, 420 - 2 * SIDE_MARGIN, TILE_MIN_W, 52, s);
    CHECK(one.rows == 1);
    CHECK(one.height == 52);
    CHECK(one.tiles.back().x + TILE_MIN_W <= 420 - 2 * SIDE_MARGIN);
    CHECK(one.tiles[1].x == TILE_MIN_W + DIVIDER_W);
    CHECK(one.tiles[1].divider_x > TILE_MIN_W);
    CHECK(one.tiles[1].divider_x < one.tiles[1].x);
    CHECK(one.tiles[2].divider_x == -1);
    // Every width: no tile leaves the row, none overlap, and the height covers the rows.
    for (int width = TILE_MIN_W; width < 460; width += 7) {
        const TileLayout l = layout_tiles(h2c_dividers, width, TILE_MIN_W, 52, s);
        REQUIRE(l.tiles.size() == h2c_dividers.size());
        CHECK(l.height == l.rows * 52 + (l.rows - 1) * TILE_GAP);
        for (size_t i = 0; i < l.tiles.size(); ++i) {
            CHECK(l.tiles[i].x + TILE_MIN_W <= width);
            if (i > 0 && l.tiles[i].y == l.tiles[i - 1].y)
                CHECK(l.tiles[i].x >= l.tiles[i - 1].x + TILE_MIN_W + TILE_GAP);
        }
    }
    CHECK(layout_tiles(h2c_dividers, TILE_MIN_W, TILE_MIN_W, 52, s).rows == 7);
    // Not laid out yet: one row. No tiles: no height.
    CHECK(layout_tiles(h2c_dividers, 0, TILE_MIN_W, 52, s).rows == 1);
    CHECK(layout_tiles({}, 300, TILE_MIN_W, 52, s).height == 0);
}

TEST_CASE("Folded nozzle section: one line that tells the nozzles apart", "[PrinterSection][Summary]")
{
    CHECK(nozzle_strip_summary(h2c({ 0.4, 0.4, 0.4, 0.4, 0.4, 0.4 })) == "L 0.4" DOT "R 6" TIMES "0.4");
    CHECK(nozzle_strip_summary(h2c({ 0.4, 0.4, 0.4, 0.4, 0.4, 0.6 }, { nvtStandard, nvtStandard, nvtStandard, nvtStandard, nvtStandard, nvtHighFlow })) ==
          "L 0.4" DOT "R 5" TIMES "0.4, 1" TIMES "0.6 HF");
    // Empty positions are left out; an empty rack still shows.
    CHECK(nozzle_strip_summary(h2c({ 0.4, 0., 0.4, 0., 0., 0. })) == "L 0.4" DOT "R 2" TIMES "0.4");
    CHECK(nozzle_strip_summary(h2c({ 0., 0. })) == "L 0.4" DOT "R -");
    // H2D.
    CHECK(nozzle_strip_summary({ tile(0, 0, "L", 0.4), tile(1, 0, "R", 0.4, nvtHighFlow) }) == "L 0.4" DOT "R 0.4 HF");
    // U1: tools with the same nozzle share an entry, also when they are not neighbours.
    auto u1 = [](double a, double b, double c, double d) {
        return std::vector<NozzleStripTile>{ tile(0, 0, "T1", a), tile(1, 0, "T2", b), tile(2, 0, "T3", c), tile(3, 0, "T4", d) };
    };
    CHECK(nozzle_strip_summary(u1(0.4, 0.4, 0.4, 0.4)) == "T1-T4 0.4");
    CHECK(nozzle_strip_summary(u1(0.4, 0.4, 0.4, 0.6)) == "T1-T3 0.4" DOT "T4 0.6");
    CHECK(nozzle_strip_summary(u1(0.4, 0.6, 0.4, 0.4)) == "T1, T3-T4 0.4" DOT "T2 0.6");
    // A toolchanger whose second tool has a rack.
    CHECK(nozzle_strip_summary({ tile(0, 0, "T1", 0.4), tile(1, 1, "T2.1", 0.4), tile(1, 2, "T2.2", 0.6) }) ==
          "T1 0.4" DOT "T2 1" TIMES "0.4, 1" TIMES "0.6");
    // One extruder with a rack has no name to show; one nozzle is just its size.
    CHECK(nozzle_strip_summary({ tile(0, 1, "1", 0.4), tile(0, 2, "2", 0.4), tile(0, 3, "3", 0.4, nvtTPU285) }) ==
          "2" TIMES "0.4, 1" TIMES "0.4 TPU285");
    CHECK(nozzle_strip_summary({ tile(0, 0, "1", 0.4) }) == "0.4");
    CHECK(nozzle_strip_summary({ tile(0, 0, "1", 0.6, nvtHighFlow) }) == "0.6 HF");
    CHECK(nozzle_strip_summary({}).empty());

    // Nozzles that differ in one size or flow type never read alike.
    std::set<std::string> lines;
    size_t                count = 0;
    for (double left : { 0.2, 0.4, 0.6, 0.8 })
        for (NozzleVolumeType left_type : { nvtStandard, nvtHighFlow })
            for (double right : { 0.2, 0.4, 0.6, 0.8 })
                for (NozzleVolumeType right_type : { nvtStandard, nvtHighFlow }) {
                    lines.insert(nozzle_strip_summary({ tile(0, 0, "L", left, left_type), tile(1, 0, "R", right, right_type) }));
                    ++count;
                }
    CHECK(lines.size() == count);
}
