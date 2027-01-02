#include "PrintHostDevicesDialog.hpp"

#include <wx/button.h>
#include <wx/choice.h>
#include <wx/dataview.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/utils.h>

#include <thread>

#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"
#include "PhysicalPrinterDialog.hpp"
#include "PrinterWebView.hpp"
#include "ElegooCanvasUI.hpp"
#include "CrealityDiscoveryDialog.hpp"
#include "RemoteHub.hpp"
#include "SnapmakerLan.hpp"
#include "Tab.hpp"
#include "format.hpp"
#include "Widgets/Button.hpp"
#include "../Utils/PrintHost.hpp"
#include "../Utils/CrealityHostDiscovery.hpp"
#include "../Utils/PrintersMonitor.hpp"

namespace Slic3r {
namespace GUI {

using PrintHostDevices::Device;

// The host types a person can pick here: everything the preset's own host_type offers, taken from
// the same option definition so this list never drifts from PrintConfig's.
static void host_type_choices(std::vector<std::string>& keys, wxArrayString& labels)
{
    const ConfigOptionDef* def = print_config_def.get("host_type");
    if (!def)
        return;
    for (size_t i = 0; i < def->enum_values.size(); ++i) {
        keys.push_back(def->enum_values[i]);
        labels.Add(i < def->enum_labels.size() ? _(def->enum_labels[i]) : from_u8(def->enum_values[i]));
    }
}

static wxString host_type_label(const std::string& key)
{
    std::vector<std::string> keys;
    wxArrayString            labels;
    host_type_choices(keys, labels);
    for (size_t i = 0; i < keys.size(); ++i)
        if (keys[i] == key)
            return labels[i];
    return from_u8(key);
}

// ------------------------------------------------------------ the row editor ----

// Alias, address and the credentials of one device. Deliberately the same fields as the
// single-address host editor, so nothing new has to be explained.
class PrintHostDeviceEditDialog : public DPIDialog
{
public:
    PrintHostDeviceEditDialog(wxWindow* parent, const wxString& title, const Device& d)
        : DPIDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
        , m_device(d)
    {
        host_type_choices(m_type_keys, m_type_labels);

        auto* grid = new wxFlexGridSizer(2, FromDIP(6), FromDIP(8));
        grid->AddGrowableCol(1, 1);

        auto row = [this, grid](const wxString& label, wxWindow* ctrl) {
            auto* text = new wxStaticText(this, wxID_ANY, label);
            grid->Add(text, 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(ctrl, 1, wxEXPAND);
        };

        m_alias   = new wxTextCtrl(this, wxID_ANY, from_u8(d.alias), wxDefaultPosition, wxSize(FromDIP(280), -1));
        m_address = new wxTextCtrl(this, wxID_ANY, from_u8(d.address));
        m_type    = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, m_type_labels);
        m_auth    = new wxChoice(this, wxID_ANY);
        m_auth->Append(_L("API key"));
        m_auth->Append(_L("HTTP digest"));
        m_apikey   = new wxTextCtrl(this, wxID_ANY, from_u8(d.apikey));
        m_user     = new wxTextCtrl(this, wxID_ANY, from_u8(d.user));
        m_password = new wxTextCtrl(this, wxID_ANY, from_u8(d.password), wxDefaultPosition, wxDefaultSize, wxTE_PASSWORD);
        m_serial   = new wxTextCtrl(this, wxID_ANY, from_u8(d.serial));
        m_serial->SetToolTip(_L("The printer's serial number. Flashforge printers need it, with the check code in API Key, to speak their local API. Other host types ignore it."));

        int sel = 0;
        for (size_t i = 0; i < m_type_keys.size(); ++i)
            if (m_type_keys[i] == d.host_type)
                sel = (int) i;
        if (!m_type_keys.empty())
            m_type->SetSelection(sel);
        m_auth->SetSelection(d.auth_type == "user" ? 1 : 0);

        row(_L("Name"), m_alias);
        row(_L("Hostname, IP or URL"), m_address);
        row(_L("Host Type"), m_type);
        row(_L("Authorization Type"), m_auth);
        row(_L("API Key / Password"), m_apikey);
        row(_L("User"), m_user);
        row(_L("Password"), m_password);
        row(_L("Serial Number"), m_serial);

        auto* top = new wxBoxSizer(wxVERTICAL);
        top->Add(grid, 1, wxEXPAND | wxALL, FromDIP(12));
        // The fork's own buttons, not wx's stock ones: same shape as every other dialog here
        // (FileArchiveDialog.cpp:378-410 is the pattern).
        auto* btns = new wxBoxSizer(wxHORIZONTAL);
        btns->AddStretchSpacer();
        auto* ok_btn = new ::Button(this, _L("OK"));
        ok_btn->SetStyle(ButtonStyle::Confirm, ButtonType::Choice);
        ok_btn->SetId(wxID_OK);
        ok_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
        auto* cancel_btn = new ::Button(this, _L("Cancel"));
        cancel_btn->SetStyle(ButtonStyle::Regular, ButtonType::Choice);
        cancel_btn->SetId(wxID_CANCEL);
        cancel_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
        btns->Add(ok_btn, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(ButtonProps::ChoiceButtonGap()));
        btns->Add(cancel_btn, 0, wxALIGN_CENTER_VERTICAL);
        top->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));
        SetEscapeId(wxID_CANCEL);
        SetAffirmativeId(wxID_OK);
        ok_btn->SetFocus();
        SetSizer(top);
        top->SetSizeHints(this);
        CenterOnParent();

        m_auth->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { update_auth(); });
        update_auth();
        wxGetApp().UpdateDlgDarkUI(this);
    }

    Device device() const
    {
        Device d      = m_device;
        d.alias       = into_u8(m_alias->GetValue());
        d.address     = into_u8(m_address->GetValue());
        const int sel = m_type->GetSelection();
        if (sel >= 0 && sel < (int) m_type_keys.size())
            d.host_type = m_type_keys[sel];
        d.auth_type = m_auth->GetSelection() == 1 ? "user" : "key";
        d.apikey    = into_u8(m_apikey->GetValue());
        d.user      = into_u8(m_user->GetValue());
        d.password  = into_u8(m_password->GetValue());
        d.serial    = into_u8(m_serial->GetValue());
        return d;
    }

protected:
    void on_dpi_changed(const wxRect&) override { Refresh(); }
    void on_sys_color_changed() override {}

private:
    void update_auth()
    {
        const bool key = m_auth->GetSelection() != 1;
        m_apikey->Enable(key);
        m_user->Enable(!key);
        m_password->Enable(!key);
    }

    Device                   m_device;
    std::vector<std::string> m_type_keys;
    wxArrayString            m_type_labels;
    wxTextCtrl*              m_alias { nullptr };
    wxTextCtrl*              m_address { nullptr };
    wxChoice*                m_type { nullptr };
    wxChoice*                m_auth { nullptr };
    wxTextCtrl*              m_apikey { nullptr };
    wxTextCtrl*              m_user { nullptr };
    wxTextCtrl*              m_password { nullptr };
    wxTextCtrl*              m_serial { nullptr };
};

// ------------------------------------------- a Snapmaker U1 by IP address ----

// What a person reads for a U1 that was not accepted. `detail`: identify_u1()'s.
static wxString u1_check_text(SnapmakerLan::U1Check check, const std::string& address, const std::string& detail)
{
    using Check = SnapmakerLan::U1Check;
    switch (check) {
    case Check::Ok: break;
    case Check::BadAddress:
        return format_wxstr(_L("\"%1%\" is not an address. Type the printer's IP address or host name."), from_u8(address));
    case Check::Cloud:
        return _L("This is the address of the Snapmaker cloud, not of the printer. Type the printer's own address on your network.");
    case Check::NoAnswer:
        return format_wxstr(_L("No printer answered at %1%. Check that it is switched on and on the same network."), from_u8(address)) +
               (detail.empty() ? wxString() : "\n\n" + from_u8(detail));
    case Check::NotU1:
        return format_wxstr(_L("The device at %1% is not a Snapmaker U1, or it does not report its serial number. It was not added."),
                            from_u8(address));
    case Check::OtherU1:
        return format_wxstr(_L("Another U1 (\"%2%\") answers at %1%. Edit the address of this printer, or add the other one as a new device."),
                            from_u8(address), from_u8(detail));
    }
    return wxString();
}

// Name and address of one U1. OK asks the address who it is (only when it is a new address) and keeps the window
// open with the reason when that is not the printer wanted.
class U1AddressDialog : public DPIDialog
{
public:
    // `serial`: the printer being edited, "" to add one.
    U1AddressDialog(wxWindow* parent, const wxString& title, const std::string& name, const std::string& address, const std::string& serial)
        : DPIDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
        , m_serial(serial)
        , m_known_address(address)
    {
        auto* grid = new wxFlexGridSizer(2, FromDIP(6), FromDIP(8));
        grid->AddGrowableCol(1, 1);
        m_address = new wxTextCtrl(this, wxID_ANY, from_u8(address), wxDefaultPosition, wxSize(FromDIP(280), -1));
        m_address->SetName("u1_address");
        m_name = new wxTextCtrl(this, wxID_ANY, from_u8(name));
        m_name->SetName("u1_name");
        m_name->SetToolTip(_L("Leave it empty to use the name the printer gives"));
        auto* check_btn = new ::Button(this, _L("Check"));
        check_btn->SetStyle(ButtonStyle::Regular, ButtonType::Window);
        check_btn->SetToolTip(_L("Ask the printer at this address who it is"));
        auto* address_row = new wxBoxSizer(wxHORIZONTAL);
        address_row->Add(m_address, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
        address_row->Add(check_btn, 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(new wxStaticText(this, wxID_ANY, _L("IP address")), 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(address_row, 1, wxEXPAND);
        grid->Add(new wxStaticText(this, wxID_ANY, _L("Name")), 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(m_name, 1, wxEXPAND);

        auto* top = new wxBoxSizer(wxVERTICAL);
        top->Add(grid, 0, wxEXPAND | wxALL, FromDIP(12));
        m_answer = new wxStaticText(this, wxID_ANY, wxString());
        top->Add(m_answer, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));
        auto* btns = new wxBoxSizer(wxHORIZONTAL);
        btns->AddStretchSpacer();
        auto* ok_btn = new ::Button(this, _L("OK"));
        ok_btn->SetStyle(ButtonStyle::Confirm, ButtonType::Choice);
        ok_btn->SetId(wxID_OK);
        auto* cancel_btn = new ::Button(this, _L("Cancel"));
        cancel_btn->SetStyle(ButtonStyle::Regular, ButtonType::Choice);
        cancel_btn->SetId(wxID_CANCEL);
        btns->Add(ok_btn, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(ButtonProps::ChoiceButtonGap()));
        btns->Add(cancel_btn, 0, wxALIGN_CENTER_VERTICAL);
        top->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));
        SetEscapeId(wxID_CANCEL);
        SetAffirmativeId(wxID_OK);
        SetSizer(top);
        show_answer(wxString(" \n ")); // room for two lines from the start
        top->SetSizeHints(this);
        show_answer(wxString());
        CenterOnParent();

        check_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { check(); });
        ok_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (asks_printer() && !check())
                return;
            EndModal(wxID_OK);
        });
        cancel_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
        m_address->SetFocus();
        wxGetApp().UpdateDlgDarkUI(this);
    }

    // The printer that answered, when the address was asked; has_device() says so.
    bool                        has_device() const { return m_checked; }
    const SnapmakerLan::Device& device() const { return m_device; }
    std::string                 name() const { return into_u8(m_name->GetValue()); }

protected:
    void on_dpi_changed(const wxRect&) override { Refresh(); }
    void on_sys_color_changed() override {}

private:
    std::string address() const { return into_u8(m_address->GetValue()); }
    // Only a changed address has to be asked again: a printer that is switched off can still be renamed.
    bool asks_printer() const
    {
        if (m_checked && address() == m_checked_address)
            return false;
        return m_serial.empty() || address() != m_known_address;
    }
    void show_answer(const wxString& text)
    {
        m_answer->SetLabel(text);
        m_answer->Wrap(FromDIP(420));
        Layout();
        Fit();
    }
    bool check()
    {
        std::string           detail;
        SnapmakerLan::Device  found;
        SnapmakerLan::U1Check result;
        {
            wxBusyCursor wait;
            result = SnapmakerLan::identify_u1(address(), m_serial, found, detail);
        }
        m_checked = result == SnapmakerLan::U1Check::Ok;
        if (!m_checked) {
            show_answer(u1_check_text(result, address(), detail));
            return false;
        }
        m_device          = found;
        m_checked_address = address();
        if (m_name->GetValue().Trim().IsEmpty())
            m_name->SetValue(from_u8(found.name));
        show_answer(format_wxstr(_L("Found \"%1%\" (%2%)."), from_u8(found.name), from_u8(found.model)));
        return true;
    }

    std::string          m_serial, m_known_address, m_checked_address;
    bool                 m_checked { false };
    SnapmakerLan::Device m_device;
    wxTextCtrl*          m_address { nullptr };
    wxTextCtrl*          m_name { nullptr };
    wxStaticText*        m_answer { nullptr };
};

// The person's own name for a printer, where the Printers tab's Rename keeps it; the printer's own name needs none.
static void store_u1_name(const std::string& row_id, const std::string& name, const std::string& printers_name)
{
    nlohmann::json    store = PrintersMonitor::load_store_file(RemoteHub::printer_aliases_path());
    const std::string own   = PrintersMonitor::clean_alias(name) == printers_name ? std::string() : PrintersMonitor::clean_alias(name);
    if (own == PrintersMonitor::alias_of(store, row_id))
        return;
    if (PrintersMonitor::set_alias(store, row_id, own))
        PrintersMonitor::save_store_file(RemoteHub::printer_aliases_path(), store);
}

static wxString u1_status_text(const SnapmakerLan::Device& d)
{
    SnapmakerLan::Status st;
    if (!SnapmakerLan::cached_status(d, st))
        return _L("unknown");
    if (!st.online)
        return _L("Offline");
    if (st.login_required)
        return _L("Asks for a login");
    return st.state == "printing" ? _L("Printing") : st.state == "paused" ? _L("Paused") : _L("Online");
}

// ----------------------------------------------------------------- the list ----

PrintHostDevicesDialog::PrintHostDevicesDialog(wxWindow* parent, DynamicPrintConfig* config, const std::string& model_key, const wxString& model_label,
                                               bool allow_preset_switch)
    : DPIDialog(parent, wxID_ANY, _L("Devices"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    , m_config(config)
    , m_model_key(model_key)
    , m_allow_preset_switch(allow_preset_switch)
    , m_u1(m_config && PrintHostDevices::is_snapmaker_u1_model(PrintHostDevices::from_config(*m_config).printer_model))
{
    const int em = GetTextExtent("m").x;

    auto* top = new wxBoxSizer(wxVERTICAL);

    auto* header = new wxStaticText(this, wxID_ANY,
                                    model_label.IsEmpty() ?
                                        _L("The printers of this model, by address.") :
                                        format_wxstr(_L("The printers of %1%, by address. One plate can go to any of them."), model_label));
    if (m_u1)
        header->SetLabel(_L("Snapmaker U1 printers on your network, added by IP address. A printer of your Snapmaker account can be added too.\n"
                            "Once one is listed, the Device tab shows a list to choose between them and the Snapmaker account."));
    top->Add(header, 0, wxEXPAND | wxALL, FromDIP(10));

    m_list = new wxDataViewListCtrl(this, wxID_ANY);
    m_list->AppendTextColumn(_L("Name"), wxDATAVIEW_CELL_INERT, 14 * em, wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
    m_list->AppendTextColumn(_L("Hostname, IP or URL"), wxDATAVIEW_CELL_INERT, 18 * em, wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
    m_list->AppendTextColumn(_L("Host Type"), wxDATAVIEW_CELL_INERT, 10 * em, wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
    // Phase 2 fills this in from the same probe the hub uses; until then it says so rather than
    // pretending a printer is offline.
    m_list->AppendTextColumn(_L("Status"), wxDATAVIEW_CELL_INERT, 10 * em, wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
    top->Add(m_list, 1, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(10));

    // The fork's Button/StateColor, styled through Button::SetStyle - the same call every other
    // dialog here makes (FileArchiveDialog.cpp:378-410, MsgDialog.cpp:166-170), so these follow the
    // dark-mode palette instead of being the only stock wxButtons in the app.
    auto* btns   = new wxBoxSizer(wxHORIZONTAL);
    auto  make   = [this](const wxString& label, ButtonStyle style) {
        auto* b = new ::Button(this, label);
        b->SetStyle(style, ButtonType::Choice);
        return b;
    };
    m_btn_add        = make(_L("Add") + dots, ButtonStyle::Regular);
    // Creality K-series only: their per-device DNS-SD names are invisible to the Bonjour browser.
    m_btn_find       = make(_L("Find on network") + dots, ButtonStyle::Regular);
    m_btn_find->SetToolTip(_L("Search this network for Creality K-series printers and add the one you pick"));
    {
        const Device from = m_config ? PrintHostDevices::from_config(*m_config) : Device();
        m_btn_find->Show(CrealityHostDiscovery::applies_to(from.host_type, from.printer_model));
    }
    m_btn_edit       = make(_L("Edit") + dots, ButtonStyle::Regular);
    m_btn_remove     = make(_L("Remove"), ButtonStyle::Alert);
    m_btn_test       = make(_L("Test"), ButtonStyle::Regular);
    // A Centauri Carbon 1 on Elegoo Link: what its CANVAS says, redacted, into the log folder, so a
    // payload can be sent in without anything identifying the printer.
    m_btn_canvas     = make(_L("Capture Canvas data"), ButtonStyle::Regular);
    m_btn_canvas->SetToolTip(_L("Read the CANVAS of the selected printer and save it, without its serial number, "
                                "mainboard id or address, as a JSON file in the log folder"));
    m_btn_canvas->Show(canvas_capable_model(m_model_key));
    m_btn_connection = make(_L("Edit connection") + dots, ButtonStyle::Regular);
    m_btn_connection->SetToolTip(_L("The printer preset's own address and credentials"));
    m_btn_close      = make(_L("Close"), ButtonStyle::Confirm);
    m_btn_close->SetId(wxID_CANCEL);
    // The preset's own address is not used for a U1.
    m_btn_connection->Show(!m_u1);
    const int gap = FromDIP(ButtonProps::ChoiceButtonGap());
    btns->Add(m_btn_add, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    btns->Add(m_btn_find, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    btns->Add(m_btn_edit, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    btns->Add(m_btn_remove, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    btns->Add(m_btn_test, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    btns->Add(m_btn_canvas, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    btns->AddStretchSpacer();
    btns->Add(m_btn_connection, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    btns->Add(m_btn_close, 0, wxALIGN_CENTER_VERTICAL);
    top->Add(btns, 0, wxEXPAND | wxALL, FromDIP(10));

    SetSizer(top);
    SetSize(wxSize(66 * em, 28 * em));
    CenterOnParent();

    m_btn_add->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_add(); });
    m_btn_find->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_find(); });
    m_btn_edit->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_edit(); });
    m_btn_remove->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_remove(); });
    m_btn_test->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_test(); });
    m_btn_canvas->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_capture_canvas(); });
    m_btn_connection->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_edit_connection(); });
    m_btn_close->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
    m_list->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED, [this](wxDataViewEvent&) { update_buttons(); });
    m_list->Bind(wxEVT_DATAVIEW_ITEM_ACTIVATED, [this](wxDataViewEvent&) { on_edit(); });

    // Tab walks the list first, then the buttons left to right; Esc closes.
    m_btn_add->MoveAfterInTabOrder(m_list);
    m_btn_find->MoveAfterInTabOrder(m_btn_add);
    m_btn_edit->MoveAfterInTabOrder(m_btn_find);
    m_btn_remove->MoveAfterInTabOrder(m_btn_edit);
    m_btn_test->MoveAfterInTabOrder(m_btn_remove);
    m_btn_canvas->MoveAfterInTabOrder(m_btn_test);
    m_btn_connection->MoveAfterInTabOrder(m_btn_canvas);
    m_btn_close->MoveAfterInTabOrder(m_btn_connection);
    SetEscapeId(wxID_CANCEL);
    m_list->SetFocus();

    wxGetApp().UpdateDlgDarkUI(this);
    wxGetApp().UpdateDVCDarkUI(m_list);

    reload();
    if (m_u1)
        read_u1_status();
}

void PrintHostDevicesDialog::reload()
{
    if (m_u1) {
        reload_u1();
        return;
    }
    const int keep = m_list->GetSelectedRow();
    m_devices      = PrintHostDevices::devices(m_model_key);
    m_last_used    = PrintHostDevices::last_used_id(m_model_key);
    m_list->DeleteAllItems();
    for (const Device& d : m_devices) {
        wxVector<wxVariant> row;
        wxString            name = from_u8(d.display_name());
        // Not "the current printer" - only where the last plate went, which is what the send
        // dialog will preselect.
        if (!m_last_used.empty() && d.id == m_last_used)
            name += " " + _L("(last used)");
        row.push_back(wxVariant(name));
        row.push_back(wxVariant(from_u8(d.address)));
        row.push_back(wxVariant(host_type_label(d.host_type)));
        row.push_back(wxVariant(_L("unknown")));
        m_list->AppendItem(row);
    }
    if (keep != wxNOT_FOUND && keep < (int) m_devices.size())
        m_list->SelectRow(keep);
    update_buttons();
}

bool PrintHostDevicesDialog::selected(Device& out) const
{
    const int row = m_list->GetSelectedRow();
    if (row == wxNOT_FOUND || row >= (int) m_devices.size())
        return false;
    out = m_devices[row];
    return true;
}

void PrintHostDevicesDialog::update_buttons()
{
    const bool has = m_list->GetSelectedRow() != wxNOT_FOUND;
    m_btn_edit->Enable(has);
    m_btn_remove->Enable(has);
    m_btn_test->Enable(has);
    Device d;
    m_btn_canvas->Enable(has && selected(d) && d.host_type == "elegoolink");
}

void PrintHostDevicesDialog::reload_u1()
{
    const int keep = m_list->GetSelectedRow();
    m_devices.clear();
    m_list->DeleteAllItems();
    for (const SnapmakerLan::Device& u : SnapmakerLan::by_ip_devices()) {
        Device d;
        d.id      = "sm:" + u.id;
        d.alias   = u.name;
        d.address = SnapmakerLan::address_of(u);
        m_devices.push_back(d);
        wxVector<wxVariant> row;
        row.push_back(wxVariant(from_u8(d.alias)));
        row.push_back(wxVariant(from_u8(d.address)));
        row.push_back(wxVariant(from_u8(u.model)));
        row.push_back(wxVariant(u1_status_text(u)));
        m_list->AppendItem(row);
    }
    if (keep != wxNOT_FOUND && keep < (int) m_devices.size())
        m_list->SelectRow(keep);
    update_buttons();
}

void PrintHostDevicesDialog::read_u1_status()
{
    const std::vector<SnapmakerLan::Device> list = SnapmakerLan::by_ip_devices();
    if (list.empty())
        return;
    std::thread([this, list, alive = std::weak_ptr<bool>(m_alive)]() {
        try {
            SnapmakerLan::status_all(list, 6000);
        } catch (...) {}
        wxGetApp().CallAfter([this, alive]() {
            auto a = alive.lock();
            if (a && *a)
                reload_u1();
        });
    }).detach();
}

void PrintHostDevicesDialog::on_add_u1()
{
    U1AddressDialog dlg(this, _L("Add a U1 by IP address"), std::string(), std::string(), std::string());
    if (dlg.ShowModal() != wxID_OK || !dlg.has_device())
        return;
    const std::string row_id = "sm:" + dlg.device().id;
    SnapmakerLan::by_ip_add(dlg.device());
    store_u1_name(row_id, dlg.name(), dlg.device().name);
    // The Device tab goes to the printer that was just added.
    PrinterWebView::show_u1(row_id);
    reload();
    read_u1_status();
}

void PrintHostDevicesDialog::on_edit_u1()
{
    Device d;
    if (!selected(d))
        return;
    U1AddressDialog dlg(this, _L("Edit the device"), d.alias, d.address, d.id.substr(3));
    if (dlg.ShowModal() != wxID_OK)
        return;
    if (dlg.has_device())
        SnapmakerLan::by_ip_add(dlg.device());
    SnapmakerLan::Device card;
    const bool           known = SnapmakerLan::find(d.id.substr(3), card);
    // An unchanged name is not a name of the person's own: the printer may still be renamed on its screen.
    if (dlg.name() != d.alias)
        store_u1_name(d.id, dlg.name(), known ? card.name : std::string());
    reload();
    read_u1_status();
}

void PrintHostDevicesDialog::on_remove_u1()
{
    Device d;
    if (!selected(d))
        return;
    MessageDialog ask(this, format_wxstr(_L("Remove \"%1%\" from the printers added by IP address?"), from_u8(d.alias)), _L("Devices"),
                      wxICON_QUESTION | wxYES_NO);
    if (ask.ShowModal() != wxID_YES)
        return;
    SnapmakerLan::by_ip_remove(d.id);
    reload();
}

void PrintHostDevicesDialog::on_test_u1()
{
    Device d;
    if (!selected(d))
        return;
    std::string           detail;
    SnapmakerLan::Device  found;
    SnapmakerLan::U1Check check;
    {
        wxBusyCursor wait;
        check = SnapmakerLan::identify_u1(d.address, d.id.substr(3), found, detail);
    }
    if (check == SnapmakerLan::U1Check::Ok)
        show_info(this, format_wxstr(_L("\"%1%\" answers at %2%."), from_u8(d.alias), from_u8(d.address)), _L("Success!"));
    else
        show_error(this, u1_check_text(check, d.address, detail));
    read_u1_status();
}

void PrintHostDevicesDialog::on_add()
{
    if (m_u1) {
        on_add_u1();
        return;
    }
    Device seed;
    // A new device starts from the preset's own host type and model, which is nearly always right.
    if (m_config) {
        const Device from  = PrintHostDevices::from_config(*m_config);
        seed.host_type     = from.host_type;
        seed.printer_model = from.printer_model;
    }
    PrintHostDeviceEditDialog dlg(this, _L("Add a device"), seed);
    if (dlg.ShowModal() != wxID_OK)
        return;
    Device      d = dlg.device();
    std::string error;
    if (!PrintHostDevices::add(m_model_key, d, error)) {
        show_error(this, from_u8(error));
        return;
    }
    reload();
}

void PrintHostDevicesDialog::on_find()
{
    CrealityDiscoveryDialog dlg(this, _L("Add"));
    if (dlg.ShowModal() != wxID_OK || dlg.selected().ip.empty())
        return;
    const CrealityHost host = dlg.selected();

    const Device current      = m_config ? PrintHostDevices::from_config(*m_config) : Device();
    std::string  target_key   = m_model_key;
    std::string  target_model = current.printer_model;
    std::string  switch_to;
    // A known model that is not this list's model belongs in its own model's list, with its own
    // system preset. An unknown model (no /info, or a code not in the table) is never guessed at:
    // it is added here, by address only.
    if (!host.printer_model.empty() && host.printer_model != current.printer_model) {
        std::vector<CrealityHostDiscovery::PresetRef> refs;
        if (PresetBundle* bundle = wxGetApp().preset_bundle) {
            for (const Preset& p : bundle->printers) {
                const auto* pm = p.config.option<ConfigOptionString>("printer_model");
                const auto* pv = p.config.option<ConfigOptionString>("printer_variant");
                refs.push_back({p.name, pm ? pm->value : std::string(), pv ? pv->value : std::string(), p.is_system, p.is_visible});
            }
        }
        switch_to = CrealityHostDiscovery::pick_printer_preset(refs, host.printer_model);
        if (switch_to.empty()) {
            show_error(this, format_wxstr(_L("This printer is a %1%, and no %1% printer preset is enabled. "
                                             "Add it in the printer selection first, then search again."),
                                          from_u8(host.printer_model)));
            return;
        }
        target_model = host.printer_model;
        target_key   = PrintHostDevices::model_key(host.printer_model, switch_to);
    }

    Device d;
    d.alias         = host.label();
    d.address       = host.ip;
    d.host_type     = PrintHostDevices::host_type_key(htCrealityPrint);
    d.printer_model = target_model;
    std::string error;
    const bool  added = PrintHostDevices::add(target_key, d, error);
    // Already in that list: nothing to add, the rest (the preset switch) still applies.
    if (!added) {
        bool known = false;
        for (const Device& e : PrintHostDevices::devices(target_key))
            known = known || PrintHostDevices::normalize_address(e.address) == PrintHostDevices::normalize_address(d.address);
        if (!known) {
            show_error(this, from_u8(error));
            return;
        }
    }
    if (target_key == m_model_key) {
        reload();
        if (!added)
            show_info(this, format_wxstr(_L("%1% is already in this list."), from_u8(host.ip)), _L("Devices"));
        return;
    }

    // A different model: it went into that model's list. Offer that model's preset.
    if (!m_allow_preset_switch) {
        show_info(this,
                  format_wxstr(_L("This printer is a %1%. It was added to the devices of %1%; select the printer preset "
                                  "\"%2%\" to send to it."),
                               from_u8(host.printer_model), from_u8(switch_to)),
                  _L("Devices"));
        return;
    }
    MessageDialog ask(this,
                      format_wxstr(_L("This printer is a %1%. It was added to the devices of %1%.\n\n"
                                      "Switch the printer preset to \"%2%\" now?"),
                                   from_u8(host.printer_model), from_u8(switch_to)),
                      _L("Devices"), wxICON_QUESTION | wxYES_NO);
    if (ask.ShowModal() == wxID_YES) {
        m_preset_to_select = switch_to;
        EndModal(wxID_OK);
    }
}

void PrintHostDevicesDialog::on_edit()
{
    if (m_u1) {
        on_edit_u1();
        return;
    }
    Device d;
    if (!selected(d))
        return;
    PrintHostDeviceEditDialog dlg(this, _L("Edit the device"), d);
    if (dlg.ShowModal() != wxID_OK)
        return;
    Device      edited = dlg.device();
    std::string error;
    if (!PrintHostDevices::update(m_model_key, edited, error)) {
        show_error(this, from_u8(error));
        return;
    }
    reload();
}

void PrintHostDevicesDialog::on_remove()
{
    if (m_u1) {
        on_remove_u1();
        return;
    }
    Device d;
    if (!selected(d))
        return;
    MessageDialog ask(this, format_wxstr(_L("Remove \"%1%\" from this printer's devices?"), from_u8(d.display_name())), _L("Devices"),
                      wxICON_QUESTION | wxYES_NO);
    if (ask.ShowModal() != wxID_YES)
        return;
    PrintHostDevices::remove(m_model_key, d.id);
    reload();
}

void PrintHostDevicesDialog::on_test()
{
    if (m_u1) {
        on_test_u1();
        return;
    }
    Device d;
    if (!selected(d))
        return;
    if (!m_config) {
        show_error(this, _L("Could not get a valid Printer Host reference"));
        return;
    }
    // The same test the single-address editor runs, against a copy of the preset's config with this
    // device's address and credentials in it - the preset itself is not touched.
    DynamicPrintConfig cfg = PrintHostDevices::config_for(d, *m_config);
    std::unique_ptr<PrintHost> host(PrintHost::get_print_host(&cfg, false));
    if (!host) {
        show_error(this, _L("Could not get a valid Printer Host reference"));
        return;
    }
    wxString msg;
    bool     result;
    {
        wxBusyCursor wait;
        result = host->test(msg);
    }
    if (result)
        show_info(this, host->get_test_ok_msg(), _L("Success!"));
    else
        show_error(this, host->get_test_failed_msg(msg));
}

void PrintHostDevicesDialog::on_capture_canvas()
{
    Device d;
    if (!selected(d) || d.host_type != "elegoolink")
        return;
    capture_canvas_data(this, d.address, m_model_key);
}

// The preset's own address, for whoever wants exactly that. It is behind a click on purpose: the
// sidebar's connection icon used to open this editor unasked, which is how a list of printers ended
// up looking like one printer's settings page.
void PrintHostDevicesDialog::on_edit_connection()
{
    wxGetApp().sm_disconnect_current_machine();
    PhysicalPrinterDialog dlg(this);
    dlg.ShowModal();
    // The address the editor just saved may be one this model has never seen.
    if (PresetBundle* bundle = wxGetApp().preset_bundle) {
        try {
            PrintHostDevices::migrate_from_presets(*bundle);
        } catch (...) {}
    }
    reload();
}

void PrintHostDevicesDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    const int em = GetTextExtent("m").x;
    SetSize(wxSize(66 * em, 28 * em));
    Refresh();
}

void show_print_host_devices_dialog(wxWindow* parent, DynamicPrintConfig* config)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (!bundle)
        return;
    const Preset&     preset = bundle->printers.get_edited_preset();
    const std::string key    = PrintHostDevices::model_key_for(preset);
    const std::string label  = PrintHostDevices::from_config(preset.config).printer_model;
    // First time this model is looked at, the preset's own address becomes device 1 (a U1 has a list of its own).
    if (!PrintHostDevices::is_snapmaker_u1_model(label)) {
        try {
            PrintHostDevices::migrate_from_presets(*bundle);
        } catch (...) {}
    }
    // Opened with a config, it sits on top of the host editor, which is editing the selected preset:
    // switching presets underneath that is not allowed.
    PrintHostDevicesDialog dlg(parent, config ? config : &bundle->printers.get_edited_preset().config, key,
                               from_u8(label.empty() ? preset.name : label), config == nullptr);
    dlg.ShowModal();
    if (!dlg.preset_to_select().empty()) {
        if (Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINTER))
            tab->select_preset(dlg.preset_to_select());
    }
}

} // namespace GUI
} // namespace Slic3r
