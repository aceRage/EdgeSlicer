#pragma once

#include <functional>
#include <vector>

#include <wx/panel.h>
#include <wx/string.h>

#include "StateHandler.hpp"

class Button;
class StaticBox;

namespace Slic3r
{
namespace GUI
{

class SegmentedToggle : public wxPanel
{
public:
    using SelectionCallback = std::function<void(int index)>;

    // Boxed: pill container with a filled selected segment (default).
    // Plain: borderless text only; selected item is colored+bold, no fill/container.
    // Pill: rounded container in the page background color; the selected segment
    // is a solid filled rounded accent button, inactive segments are grey text
    // with a subtle hover fill.
    enum class Style { Boxed, Plain, Pill };

    SegmentedToggle(wxWindow* parent,
                    const std::vector<wxString>& options,
                    int selectedIndex = 0,
                    Style style = Style::Boxed);

    void setSelected(int index);
    int  getSelected() const;
    // The tooltip of one segment's button.
    void setSegmentToolTip(int index, const wxString& tip);
    // Narrower segments than the default 80 DIP (Boxed / Pill), e.g. for a crowded header row.
    void setButtonMinWidth(int width_dip);
    // Another height than the default (Boxed / Pill), in pixels.
    void setHeight(int height);
    int  segmentCount() const { return int(m_buttons.size()); }

    void bindSelectionCallback(SelectionCallback cb);

private:
    void onButtonClicked(int index);
    void applyButtonColors(int index, bool selected);

    Style                  m_style = Style::Boxed;
    StaticBox*             m_pContainer = nullptr;
    std::vector<Button*>   m_buttons;
    int                    m_selectedIndex = 0;
    SelectionCallback      m_selectionCallback = nullptr;

    StateColor m_unselectedBg;
    StateColor m_unselectedFg;
    StateColor m_selectedBg;
    StateColor m_selectedFg;
};

} // namespace GUI
} // namespace Slic3r
