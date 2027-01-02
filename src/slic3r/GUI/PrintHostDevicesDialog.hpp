#ifndef slic3r_PrintHostDevicesDialog_hpp_
#define slic3r_PrintHostDevicesDialog_hpp_

#include <memory>
#include <string>
#include <vector>

#include "GUI_Utils.hpp"
#include "../Utils/PrintHostDevices.hpp"

class Button;
class wxDataViewListCtrl;
class wxStaticText;

namespace Slic3r {

class DynamicPrintConfig;

namespace GUI {

// The device list of one printer model: alias, address, host type and status.
//
// No device is "the" device. The preset keeps whatever address the user typed into it and this
// dialog never writes to it; a send picks a device from this list at send time, and the only thing
// the store remembers is which one that was last time (last_used_id), so the next send can
// preselect it.
//
// For a Snapmaker U1 the list is the printers added by IP address (SnapmakerLan::by_ip_devices): Add asks the
// address who it is and takes a U1 only, and the row ids are "sm:<serial>". The printers of the Snapmaker account
// are not listed here; the Device tab's picker shows both.
class PrintHostDevicesDialog : public DPIDialog
{
public:
    // allow_preset_switch: the Creality search may offer to select the found printer's own preset
    // (only when nothing else is editing the current preset, i.e. not opened from the host editor).
    PrintHostDevicesDialog(wxWindow* parent, DynamicPrintConfig* config, const std::string& model_key, const wxString& model_label,
                           bool allow_preset_switch = false);
    ~PrintHostDevicesDialog() override { *m_alive = false; }

    // The printer preset to select once this dialog has closed, "" for none.
    const std::string& preset_to_select() const { return m_preset_to_select; }

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;
    void on_sys_color_changed() override {}

private:
    enum Column { COL_ALIAS, COL_ADDRESS, COL_TYPE, COL_STATUS };

    void reload();
    void on_add();
    void on_edit();
    void on_remove();
    void on_test();
    // Elegoo Centauri Carbon 1: the redacted CANVAS diagnostic (ElegooCanvasUI.hpp).
    void on_capture_canvas();
    // The old single-address editor (PhysicalPrinterDialog), behind an explicit click. Nothing
    // else opens it any more: the sidebar's connection icon lands on this list instead.
    void on_edit_connection();
    // Creality K-series: search the LAN and add the printer picked (CrealityDiscoveryDialog).
    void on_find();
    void update_buttons();
    // The Snapmaker U1's versions of the above.
    void reload_u1();
    void on_add_u1();
    void on_edit_u1();
    void on_remove_u1();
    void on_test_u1();
    // Asks the listed printers how they are, off the GUI thread, and shows it in the Status column.
    void read_u1_status();
    // The device the row is on, false when nothing is selected.
    bool selected(PrintHostDevices::Device& out) const;

    DynamicPrintConfig*                     m_config { nullptr };
    std::string                             m_model_key;
    std::vector<PrintHostDevices::Device>   m_devices;
    std::string                             m_last_used;
    bool                                    m_allow_preset_switch { false };
    bool                                    m_u1 { false }; // the preset is a Snapmaker U1's
    std::shared_ptr<bool>                   m_alive { std::make_shared<bool>(true) };
    std::string                             m_preset_to_select;

    wxDataViewListCtrl* m_list { nullptr };
    Button*             m_btn_add { nullptr };
    Button*             m_btn_find { nullptr };
    Button*             m_btn_edit { nullptr };
    Button*             m_btn_remove { nullptr };
    Button*             m_btn_test { nullptr };
    Button*             m_btn_canvas { nullptr };
    Button*             m_btn_connection { nullptr };
    Button*             m_btn_close { nullptr };
};

// Opens the dialog for the printer preset that is selected right now, after importing that preset's
// own print_host as device 1 if it has never been imported. Safe to call with no preset bundle
// (does nothing).
void show_print_host_devices_dialog(wxWindow* parent, DynamicPrintConfig* config = nullptr);

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_PrintHostDevicesDialog_hpp_
