#pragma once

// The tab gear's popup (owner 2026-12-03): one checkbox per tab, "Show all tabs" at the bottom. It
// stays open while tabs are toggled (each toggle applies at once) and closes on a click outside,
// Esc, or the gear. Prepare, Preview and Device are shown checked and locked. Rules in
// TabVisibility.hpp; MainFrame owns the hidden set and applies the changes.

#include "Widgets/PopupWindow.hpp"

#include <functional>
#include <string>
#include <vector>

class CheckBox;
class Button;
class wxPanel;

namespace Slic3r::GUI {

class TabVisibilityPopup : public PopupWindow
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

private:
    std::vector<Row>                              m_rows;
    std::vector<CheckBox*>                        m_boxes;
    Button*                                       m_show_all{nullptr};
    wxPanel*                                      m_panel{nullptr};
    std::function<void(const std::string&, bool)> m_on_toggle;
    std::function<void()>                         m_on_show_all;
    std::function<void()>                         m_on_dismissed;
};

} // namespace Slic3r::GUI
