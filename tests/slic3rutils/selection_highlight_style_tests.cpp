#include <catch2/catch.hpp>

#include "slic3r/GUI/SelectionHighlightStyle.hpp"

using namespace Slic3r::GUI;

TEST_CASE("Selection highlight style parses the three stored values", "[SelectionHighlight]")
{
    CHECK(parse_selection_highlight_kind("glow") == SelectionHighlightKind::Glow);
    CHECK(parse_selection_highlight_kind("thin") == SelectionHighlightKind::Thin);
    CHECK(parse_selection_highlight_kind("none") == SelectionHighlightKind::None);
}

TEST_CASE("Selection highlight style falls back to Glow for unknown values", "[SelectionHighlight]")
{
    CHECK(parse_selection_highlight_kind("") == SelectionHighlightKind::Glow);
    CHECK(parse_selection_highlight_kind("None") == SelectionHighlightKind::Glow);
    CHECK(parse_selection_highlight_kind("outline") == SelectionHighlightKind::Glow);
    CHECK(parse_selection_highlight_kind("thin ") == SelectionHighlightKind::Glow);
}

TEST_CASE("Selection highlight style values round-trip", "[SelectionHighlight]")
{
    for (SelectionHighlightKind kind : {SelectionHighlightKind::Glow, SelectionHighlightKind::Thin, SelectionHighlightKind::None})
        CHECK(parse_selection_highlight_kind(selection_highlight_kind_value(kind)) == kind);
}
