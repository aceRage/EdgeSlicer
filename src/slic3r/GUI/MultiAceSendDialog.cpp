#include "MultiAceSendDialog.hpp"

#include <boost/algorithm/string/trim.hpp>

#include <wx/combobox.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "SnapmakerLan.hpp"
#include "Widgets/Button.hpp"
#include "../Utils/MultiAceSend.hpp"

namespace Slic3r {
namespace GUI {

MultiAceSendDialog::MultiAceSendDialog(wxWindow* parent, const std::vector<std::string>& addresses, const std::string& file_name,
                                       bool all_plates)
    : MsgDialog(parent, _L("Send to multiACE"),
                _L("The plate goes to the multiACE inbox on the printer. multiACE matches the filaments to the loaded spools "
                   "and plans the swaps in its preflight; nothing prints until you start it there."),
                0)
{
    const int wrap = CONTENT_WIDTH * wxGetApp().em_unit();

    auto* label_address = new wxStaticText(this, wxID_ANY, _L("Printer address"));
    wxArrayString choices;
    for (const std::string& a : addresses)
        choices.Add(wxString::FromUTF8(a.c_str()));
    m_address = new wxComboBox(this, wxID_ANY, choices.IsEmpty() ? wxString() : choices[0], wxDefaultPosition, wxDefaultSize, choices,
                               wxCB_DROPDOWN);
    m_address->SetToolTip(_L("The printer's IP address or host name, as in http://<printer>/multiace/. EdgeSlicer sends no "
                             "password or key: multiACE's inbox is open on the local network."));

    auto* label_name = new wxStaticText(this, wxID_ANY, _L("File name"));
    m_name = new wxTextCtrl(this, wxID_ANY, wxString::FromUTF8(MultiAce::inbox_file_name(file_name).c_str()));
#ifdef __APPLE__
    m_name->OSXDisableAllSmartSubstitutions();
#endif

    auto* one_slot = new wxStaticText(this, wxID_ANY,
                                      _L("multiACE keeps one file waiting at a time: the newest upload replaces any file that is "
                                         "still waiting. If you close the preflight without printing, send the plate again."));
    one_slot->Wrap(wrap);

    content_sizer->Add(label_address);
    content_sizer->Add(m_address, 0, wxEXPAND | wxBOTTOM, VERT_SPACING / 2);
    content_sizer->Add(label_name);
    content_sizer->Add(m_name, 0, wxEXPAND | wxBOTTOM, VERT_SPACING);
    content_sizer->Add(one_slot, 0, wxBOTTOM, VERT_SPACING);
    if (all_plates) {
        auto* plates = new wxStaticText(this, wxID_ANY, _L("Only the current plate is sent: the inbox takes one file."));
        plates->Wrap(wrap);
        content_sizer->Add(plates, 0, wxBOTTOM, VERT_SPACING);
    }
    auto* snapmaker = new wxStaticText(this, wxID_ANY,
                                       _L("The Snapmaker print dialog sends to the printer without multiACE's preflight. It maps "
                                          "filaments to the four toolheads only, so use it for plates with tools T0 - T3."));
    snapmaker->Wrap(wrap);
    content_sizer->Add(snapmaker, 0, wxBOTTOM, VERT_SPACING);

    auto* btn_send = add_button(wxID_OK, true, _L("Send to multiACE"));
    // Bound after add_button's own EndModal, so this one runs first and keeps the dialog open on a bad address.
    btn_send->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (validate())
            EndModal(wxID_OK);
    });
    add_button(ID_SNAPMAKER_DIALOG, false, _L("Snapmaker print dialog"));
    add_button(wxID_CANCEL, false, _L("Cancel"));
    finalize();
}

std::string MultiAceSendDialog::address() const
{
    std::string a = m_address->GetValue().ToUTF8().data();
    boost::trim(a);
    return a;
}

std::string MultiAceSendDialog::origin() const { return MultiAce::origin_of(address()); }

std::string MultiAceSendDialog::file_name() const { return MultiAce::inbox_file_name(m_name->GetValue().ToUTF8().data()); }

bool MultiAceSendDialog::validate()
{
    const std::string a = address();
    wxString          problem;
    if (a.empty())
        problem = _L("Enter the printer's IP address or host name.");
    else if (origin().empty())
        problem = _L("This is not an address EdgeSlicer can send to. Enter the printer's IP address or host name, for example 192.168.1.50.");
    else if (SnapmakerLan::is_cloud_host(SnapmakerLan::host_of(a)))
        problem = _L("This is a cloud address, not the printer. multiACE is reached on the local network: enter the printer's own IP "
                     "address.");
    if (problem.empty()) {
        m_name->SetValue(wxString::FromUTF8(file_name().c_str()));
        return true;
    }
    MessageDialog(this, problem, _L("Send to multiACE"), wxOK | wxICON_WARNING).ShowModal();
    m_address->SetFocus();
    return false;
}

} // namespace GUI
} // namespace Slic3r
