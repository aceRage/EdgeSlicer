#pragma once

// "Read from multiACE" (docs/wiki/U1-multiACE.md, step 3): the sidebar's filament sync for a printer preset with
// multiACE virtual tools. It asks where multiACE is, reads the loaded spools (Utils/MultiAceLoadout, GET requests
// only), and shows tools T0 - T19 with colour, material, how multiACE knows the spool and the preset each would get.
// Hints (a label kept from an earlier print) start unticked. Nothing changes in the project until OK, and nothing ever
// changes on the printer: multiACE keeps the spool assignment.

#include <string>
#include <vector>

#include "GUI_Utils.hpp"
#include "../Utils/MultiAceLoadout.hpp"

class wxCheckBox;
class wxComboBox;
class wxFlexGridSizer;
class wxScrolledWindow;
class wxStaticText;

namespace Slic3r {
namespace GUI {

class Button;

class MultiAceSyncDialog : public DPIDialog
{
public:
    // `addresses`: MultiAce::address_candidates, best first (may be empty: the person types one).
    // `candidates` / `candidate_labels`: the filament presets the slots are matched against, and the name shown for each.
    MultiAceSyncDialog(wxWindow* parent, const std::vector<std::string>& addresses,
                       std::vector<FilamentSyncMatch::Candidate> candidates, std::vector<std::string> candidate_labels);

    // Reads the printer at the first address once the dialog shows (when there is one).
    int ShowModal() override;

    // After OK: the address read from (for app config), what was read and the person's ticks.
    std::string address() const;
    const MultiAce::Loadout& loadout() const { return m_loadout; }
    std::vector<bool>        take() const;

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    void read();
    void show_loadout();
    void show_message(const wxString& text);
    void update_ok();
    wxString where_text(const MultiAce::ToolSlot& slot) const;
    wxString source_text(const MultiAce::ToolSlot& slot) const;

    std::vector<FilamentSyncMatch::Candidate> m_candidates;
    std::vector<std::string>                  m_candidate_labels;
    MultiAce::Loadout                         m_loadout;
    bool                                      m_have_loadout { false };
    std::string                               m_read_address;

    wxComboBox*              m_address { nullptr };
    Button*                  m_btn_read { nullptr };
    wxStaticText*            m_status { nullptr };
    wxScrolledWindow*        m_table_panel { nullptr };
    wxFlexGridSizer*         m_table { nullptr };
    std::vector<wxCheckBox*> m_checks; // per tool, null for rows with nothing to take
    Button*                  m_btn_ok { nullptr };
    Button*                  m_btn_cancel { nullptr };
};

} // namespace GUI
} // namespace Slic3r
