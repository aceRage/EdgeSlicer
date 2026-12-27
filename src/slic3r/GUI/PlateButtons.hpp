#pragma once

#include <cstddef>
#include <vector>

// Edge: what the plate buttons at the left of the Preview show (GLCanvas3D::_render_imgui_select_plate_toolbar), apart
// from the drawing, so it is tested without the app. The buttons are a list of their own, made anew only between two
// frames; the project's plates can change at any time. So a button's index is a plate's index only while is_stale() is
// false, and nothing here reads the one list by the other's length.
namespace Slic3r { namespace GUI { namespace PlateButtons {

enum SliceState {
    UNSLICED     = 0,
    SLICING      = 1,
    SLICED       = 2,
    SLICE_FAILED = 3,
};

// One button: the plate it was made for, and whether it has the plate's picture.
struct Button
{
    std::size_t plate_id = 0;
    bool        picture  = false;
};

// True when the buttons are no longer those of the plates: another plate at some place, one more or one less, or a
// picture that was not there when the button was made. A picture the plate has lost is no reason: the button keeps its own.
inline bool is_stale(const std::vector<Button>& buttons, const std::vector<Button>& plates)
{
    if (buttons.size() != plates.size())
        return true;
    for (std::size_t i = 0; i < plates.size(); ++i)
        if (buttons[i].plate_id != plates[i].plate_id || (plates[i].picture && !buttons[i].picture))
            return true;
    return false;
}

struct PlateState
{
    SliceState state   = UNSLICED;
    float      percent = -1.0f; // of its slice; below 0 while none runs
};

inline PlateState plate_state(bool result_valid, bool ready_for_print, bool sliceable, float percent)
{
    if (result_valid)
        return {ready_for_print ? SLICED : SLICE_FAILED, percent};
    if (!sliceable)
        return {SLICE_FAILED, percent};
    return {percent < 0.0f ? UNSLICED : SLICING, percent};
}

// While "Slice all" runs: the plate that is sliced, as an index into all plates (empty ones count: it is the number on
// the plate's own button), and how far it is. The app slices the current plate, so that is the answer while no plate
// says it is being sliced, as between two plates.
struct SlicingPlate
{
    int   plate   = 0;
    float percent = 0.0f;
};

inline SlicingPlate slicing_plate(const std::vector<PlateState>& plates, int current_plate)
{
    const auto slicing = [&plates](int i) { return i >= 0 && i < int(plates.size()) && plates[i].state == SLICING; };
    if (slicing(current_plate))
        return {current_plate, plates[current_plate].percent};
    for (int i = int(plates.size()) - 1; i >= 0; --i)
        if (slicing(i))
            return {i, plates[i].percent};
    return {current_plate < 0 ? 0 : current_plate, 0.0f};
}

}}} // namespace Slic3r::GUI::PlateButtons
