#pragma once

// The tab gear's popup (owner 2026-12-03): one checkbox per tab, "Show all tabs" at the bottom. It
// stays open while tabs are toggled (each toggle applies at once) and closes on a click outside,
// Esc, or the gear. Prepare, Preview and Device are shown checked and locked. Rules in
// TabVisibility.hpp; MainFrame owns the hidden set and applies the changes.

#ifdef __WXMAC__
#include "Widgets/FFPopupWindow.hpp"
#else
#include "Widgets/PopupWindow.hpp"
#endif

#include <functional>
#include <string>
#include <vector>

class CheckBox;
class Button;
class wxPanel;
class wxWindow;

namespace Slic3r::GUI {

// On macOS wxPopupTransientWindow (wx 3.1.5) closes on a press on a checkbox inside it, before the
// checkbox toggles, so the popup could never change a tab there. There it is FFPopupWindow, the
// plain popup the FlashForge device filter uses for its checkboxes: it holds the mouse while shown,
// closes on a click outside it or when the app goes to the background, and the clicks inside are
// hit-tested here (ProcessLeftDown / ProcessLeftUp) instead of reaching the controls.
#ifdef __WXMAC__
using TabVisibilityPopupBase = FFPopupWindow;
#else
using TabVisibilityPopupBase = PopupWindow;
#endif

class TabVisibilityPopup : public TabVisibilityPopupBase
{
public:
    struct Row
    {
        std::string key;
        wxString    label;
        bool        locked{false};
        bool        shown{true};
    };

    // on_toggle(key, shown): a checkbox changed. on_show_all(): "Show all tabs". on_dismissed():
    // the popup closed (it destroys itself afterwards).
    TabVisibilityPopup(wxWindow*                                         parent,
                       const std::vector<Row>&                           rows,
                       std::function<void(const std::string&, bool)>     on_toggle,
                       std::function<void()>                             on_show_all,
                       std::function<void()>                             on_dismissed);

    // Shows the popup with its top-left at screen point `pos`, focus on the first checkbox.
    void popup_at(const wxPoint& pos);

protected:
    void OnDismiss() override;
#ifdef __WXMAC__
    void ProcessLeftDown(const wxPoint& pnt) override;
    void ProcessLeftUp(const wxPoint& pnt) override;
#endif

private:
    static constexpr int NO_TARGET = -2;
    static constexpr int SHOW_ALL  = -1;

    void toggle(size_t row);     // flips row's checkbox and reports it
    void show_all();             // "Show all tabs"
    void close();                // closes and notifies, on every platform
    int  target_at(const wxPoint& pnt) const; // row index, SHOW_ALL or NO_TARGET; pnt in this window

    std::vector<Row>                              m_rows;
    std::vector<::CheckBox*>                        m_boxes;
    std::vector<wxWindow*>                        m_names;   // each row's label
    int                                           m_pressed{NO_TARGET};
    Button*                                       m_show_all{nullptr};
    wxPanel*                                      m_panel{nullptr};
    std::function<void(const std::string&, bool)> m_on_toggle;
    std::function<void()>                         m_on_show_all;
    std::function<void()>                         m_on_dismissed;
};

} // namespace Slic3r::GUI
