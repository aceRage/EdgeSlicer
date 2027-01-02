#pragma once

// The Device tab's two multiACE tabs for a "Snapmaker U1 multiACE" printer preset (docs/wiki/U1-multiACE.md, steps 4
// and 5), next to the printer's own page and Storage:
//  - multiACE (MultiAceDevicePanel): read-only view of what multiACE+ on the printer reports - each changer unit with
//    its four slots (colour, material, how the identity is known, status), the heads and what feeds them, and whether
//    a sent file waits for the preflight - refreshed every 10 s while it is on screen, or with Refresh.
//  - multiACE preflight (MultiAcePreflightPanel): multiACE's own preflight page (http://<printer>/multiace/), where the
//    person checks the swaps and starts the print. EdgeSlicer only shows the page; it never starts a print itself.
// multiACE is separate software with its own licence; EdgeSlicer talks to it over its published HTTP interface only.

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <wx/panel.h>
#include <wx/timer.h>

#include "../Utils/MultiAceDevice.hpp"

class wxComboBox;
class wxScrolledWindow;
class wxStaticText;
class wxWebView;
class wxWebViewEvent;
class Button;

namespace Slic3r {
namespace GUI {

class MultiAceDevicePanel : public wxPanel
{
public:
    // `open_preflight` is called with the printer's web origin ("http://192.168.1.50") when the person asks for the
    // preflight.
    MultiAceDevicePanel(wxWindow* parent, std::function<void(const std::string& origin)> open_preflight);
    ~MultiAceDevicePanel() override;

    // Where multiACE may be, best first (MultiAce::address_candidates). The address in the box stays when it is still
    // offered, or when the person typed it.
    // The text in the field stays, unless the addresses are now another printer's (U1Printers::multiace_host_key).
    void set_addresses(const std::vector<std::string>& addresses);
    // The origin of the address in the box, empty when there is none.
    std::string origin() const;

    // On screen: read now (at most every 10 s on tab entry) and every 10 s after. Off screen: no requests.
    void activate();
    void deactivate();
    void refresh(bool throttled);

    void sys_color_changed();
    void msw_rescale();

private:
    // `remember`: the person chose the address (it becomes [multiace] host), not the candidate list.
    void on_address_changed(bool remember);
    void apply_colours();
    void on_result(int generation, const MultiAce::DeviceRead& result);
    void rebuild();
    void set_status(const wxString& text);

    std::function<void(const std::string&)> m_open_preflight;
    std::shared_ptr<std::atomic<bool>>      m_alive;
    int                                     m_generation { 0 };
    bool                                    m_busy { false };
    bool                                    m_active { false };
    long long                               m_last_started_ms { 0 };
    std::string                             m_host_key; // whose addresses these are
    std::string                             m_origin;
    bool                                    m_have_view { false };
    MultiAce::DeviceView                    m_view;
    MultiAce::InboxStatus                   m_inbox;
    wxTimer                                 m_timer;
    std::string                             m_signature; // what the cards were last drawn from (view_signature)
    std::vector<wxStaticText*>              m_labels;    // header labels that follow the theme

    wxComboBox*       m_address { nullptr };
    wxStaticText*     m_status { nullptr };
    wxStaticText*     m_inbox_text { nullptr };
    ::Button*         m_btn_refresh { nullptr };
    ::Button*         m_btn_preflight { nullptr };
    wxScrolledWindow* m_body { nullptr };
};

class MultiAcePreflightPanel : public wxPanel
{
public:
    explicit MultiAcePreflightPanel(wxWindow* parent);
    ~MultiAcePreflightPanel() override;

    // Shows `page_url` (MultiAce::preflight_page_url). The page is loaded only here and by Reload - never when the tab is
    // merely shown again - because opening it takes the waiting file out of multiACE's inbox.
    void open(const std::string& page_url);
    bool opened() const { return m_view != nullptr && !m_url.empty(); }
    const std::string& url() const { return m_url; }

    void sys_color_changed();
    void msw_rescale();

private:
    void on_new_window(wxWebViewEvent& evt);

    std::string   m_url;
    wxWebView*    m_view { nullptr };
    wxStaticText* m_title { nullptr };
    wxStaticText* m_placeholder { nullptr };
    ::Button*     m_btn_reload { nullptr };
    ::Button*     m_btn_browser { nullptr };
};

} // namespace GUI
} // namespace Slic3r
