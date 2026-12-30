#pragma once

// Edge: what a part's painting amounts to, shared by get_painting's file (PaintingTools.cpp) and canvas_drag's reply.

#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>

namespace Slic3r { namespace GUI { namespace Mcp {

enum class PaintKind { Supports, Seam, MultiMaterial, FuzzySkin, Inset, OpenTop };
constexpr PaintKind kPaintKinds[] = {PaintKind::Supports, PaintKind::Seam, PaintKind::MultiMaterial, PaintKind::FuzzySkin,
                                      PaintKind::Inset, PaintKind::OpenTop};
constexpr std::size_t k_max_paint_facets = 300000;

const char*             paint_kind_name(PaintKind kind);
const FacetsAnnotation& annotation_of(const ModelVolume& volume, PaintKind kind);
// Per painted state of `data`, a painting of `volume`: state, triangle_count, area (mm2), and the box around it, min
// and max, in the world `world` puts the part in. What is not painted is left out.
nlohmann::json painted_states_json(const ModelVolume& volume, PaintKind kind, const TriangleSelector::TriangleSplittingData& data,
                                   const Transform3d& world);

}}} // namespace Slic3r::GUI::Mcp
