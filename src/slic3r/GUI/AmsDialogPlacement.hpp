#pragma once

// Where the Device tab's AMS slot dialog (AMSMaterialsSetting) opens: next to the AMS panel, but
// always whole on a screen. Unit tested in tests/slic3rutils/filament_commands_tests.cpp.

#include <wx/gdicmn.h>

#include <algorithm>

namespace Slic3r { namespace GUI { namespace AmsDialogPlacement {

// `dialog` moved the least distance that puts it inside `area` (a display's client area). A dialog
// larger than the area keeps its top-left corner on it.
inline wxRect clamp_to_area(const wxRect& dialog, const wxRect& area)
{
    if (area.width <= 0 || area.height <= 0)
        return dialog;
    wxRect r = dialog;
    r.x      = std::min(r.x, area.x + area.width - r.width);
    r.y      = std::min(r.y, area.y + area.height - r.height);
    r.x      = std::max(r.x, area.x);
    r.y      = std::max(r.y, area.y);
    return r;
}

}}} // namespace Slic3r::GUI::AmsDialogPlacement
