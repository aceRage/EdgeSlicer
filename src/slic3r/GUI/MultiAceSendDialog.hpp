#pragma once

// "Send to multiACE" (docs/wiki/U1-multiACE.md): the send dialog of a printer preset with multiACE virtual tools
// (has_virtual_tools). It asks where multiACE is and under which name the plate goes, says what the inbox does with
// it, and offers the Snapmaker print dialog as the other way. The upload itself is Utils/MultiAceSend.

#include <string>
#include <vector>

#include "MsgDialog.hpp"

class wxComboBox;
class wxTextCtrl;

namespace Slic3r {
namespace GUI {

class MultiAceSendDialog : public MsgDialog
{
public:
    // What ShowModal() returns besides wxID_OK (send to multiACE) and wxID_CANCEL.
    static constexpr int ID_SNAPMAKER_DIALOG = wxID_NO;

    // `addresses`: MultiAce::address_candidates, best first (may be empty: the person types one).
    // `all_plates`: the person asked to send every plate; the inbox takes one file, so the current plate goes.
    MultiAceSendDialog(wxWindow* parent, const std::vector<std::string>& addresses, const std::string& file_name, bool all_plates);

    // As typed (trimmed), and the web origin it stands for (MultiAce::origin_of).
    std::string address() const;
    std::string origin() const;
    // MultiAce::inbox_file_name of what is in the name field.
    std::string file_name() const;

private:
    bool validate();

    wxComboBox* m_address { nullptr };
    wxTextCtrl* m_name { nullptr };
};

} // namespace GUI
} // namespace Slic3r
