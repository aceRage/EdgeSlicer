#pragma once
// Paint Split internals shared by PaintSplit.cpp, PaintSplitField.cpp and the tests. Nothing here is public API.
#include <atomic>
#include <cstddef>

namespace Slic3r {
namespace PaintSplitDetail {

// Engine switches, for the tests that measure a change against the behaviour it replaced. The shipped values are
// the defaults; nothing but a test sets them, and only between engine calls (the engine reads them from its threads).
struct EngineSwitches
{
    // true: the final rest of paint_split_assign_nearest_multi in pieces by Manifold::Decompose (before 2026-11-29),
    // which costs a pass over the whole rest per component. false: one export, split by its own connectivity.
    bool rest_decompose{ false };
    // Counts the rests split from their export (so a test can tell the path ran).
    std::atomic<size_t> rest_export_splits{ 0 };
    // true: a claim's triangles in the order the threads made them (before 2026-11-29). false: sorted by their edge keys.
    bool claim_unsorted{ false };
    // true: R3's tie rule by the normal of the one U facet the tree returns (before 2026-11-29). false: by every U facet
    // at the vertex or edge the nearest point lies on.
    bool tie_first_facet{ false };
};
EngineSwitches& engine_switches();

} // namespace PaintSplitDetail
} // namespace Slic3r
