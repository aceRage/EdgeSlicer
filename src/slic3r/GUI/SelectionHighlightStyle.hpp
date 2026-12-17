#pragma once

#include <string>

namespace Slic3r { namespace GUI {

// How the selected object or part is marked in the 3D views (app config "selection_highlight_style").
enum class SelectionHighlightKind : unsigned char
{
    Glow, // white edge (yellow in the assembly view) with a soft halo over the background
    Thin, // crisp 1-2 px outline, no halo
    None  // no outline and no halo; only the faint grey fill over the selection remains
};

// "glow", "thin" and "none" are the stored values. Anything else (empty, unknown, a value from a
// newer version) falls back to Glow, so a bad config can never hide the selection by accident.
inline SelectionHighlightKind parse_selection_highlight_kind(const std::string &value)
{
    if (value == "thin")
        return SelectionHighlightKind::Thin;
    if (value == "none")
        return SelectionHighlightKind::None;
    return SelectionHighlightKind::Glow;
}

inline const char *selection_highlight_kind_value(SelectionHighlightKind kind)
{
    switch (kind) {
    case SelectionHighlightKind::Thin: return "thin";
    case SelectionHighlightKind::None: return "none";
    default: return "glow";
    }
}

}} // namespace Slic3r::GUI
