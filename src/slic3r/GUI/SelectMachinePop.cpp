#include "SelectMachinePop.hpp"
#include "slic3r/GUI/AgentLaunch.hpp"
#include "PopupRowIcons.hpp"
#include "PopupDeviceSort.hpp"
#include "DeviceModelCode.hpp"
#include "I18N.hpp"
#include "FirewallCheckDialog.hpp"
#include "BambuSetupNoticeDialog.hpp"

#include "libslic3r/Utils.hpp"
#include "libslic3r/Thread.hpp"

#include "slic3r/Utils/WxFontUtils.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "GUI_Preview.hpp"
#include "MainFrame.hpp"
#include "format.hpp"
#include "Widgets/ProgressDialog.hpp"
#include "Widgets/RoundedRectangle.hpp"
#include "Widgets/StaticBox.hpp"
#include "ConnectPrinter.hpp"


#include <wx/progdlg.h>
#include <wx/clipbrd.h>
#include <wx/dcgraph.h>
#include <wx/mstream.h>
#include <miniz.h>
#include <algorithm>
#include "Plater.hpp"
#include "Notebook.hpp"
#include "BitmapCache.hpp"
#include "BindDialog.hpp"

namespace Slic3r { namespace GUI {

wxDEFINE_EVENT(EVT_UPDATE_WINDOWS_POSITION, wxCommandEvent);
wxDEFINE_EVENT(EVT_FINISHED_UPDATE_MACHINE_LIST, wxCommandEvent);
wxDEFINE_EVENT(EVT_UPDATE_USER_MACHINE_LIST, wxCommandEvent);
wxDEFINE_EVENT(EVT_BIND_MACHINE, wxCommandEvent);
wxDEFINE_EVENT(EVT_UNBIND_MACHINE, wxCommandEvent);
wxDEFINE_EVENT(EVT_DISSMISS_MACHINE_LIST, wxCommandEvent);
wxDEFINE_EVENT(EVT_CONNECT_LAN_PRINT, wxCommandEvent);
wxDEFINE_EVENT(EVT_EDIT_PRINT_NAME, wxCommandEvent);
wxDEFINE_EVENT(EVT_CLEAR_IPADDRESS, wxCommandEvent);


#define INITIAL_NUMBER_OF_MACHINES 0
#define LIST_REFRESH_INTERVAL 200
#define MACHINE_LIST_REFRESH_INTERVAL 2000

#define WRAP_GAP FromDIP(2)

namespace {
// The model line of a picker row: the printer definition's display name without the maker prefix
// ("H2S", "X1 Carbon", "A1 mini"). A sub-series code (O1C2-V2) is already resolved to its parent's
// printer_type; if not, the code without its revision is tried. Unknown -> "" (nothing drawn).
std::string device_model_label(MachineObject *mobj)
{
    if (!mobj || mobj->printer_type.empty()) return std::string();
    std::string name = DeviceManager::get_printer_display_name(mobj->printer_type);
    if (name.empty()) name = DeviceManager::get_printer_display_name(strip_model_revision(mobj->printer_type));
    return short_model_name(name);
}
} // namespace

MachineObjectPanel::MachineObjectPanel(wxWindow *parent, wxWindowID id, const wxPoint &pos, const wxSize &size, long style, const wxString &name)
{
    wxPanel::Create(parent, id, pos, wxDefaultSize, style, name);

    SetSize(SELECT_MACHINE_ITEM_SIZE);
    SetMinSize(SELECT_MACHINE_ITEM_SIZE);
    SetMaxSize(SELECT_MACHINE_ITEM_SIZE);

    Bind(wxEVT_PAINT, &MachineObjectPanel::OnPaint, this);

    SetBackgroundColour(StateColor::darkModeColorFor(*wxWHITE));

    m_unbind_img        = ScalableBitmap(this, "unbind", 18);
    m_edit_name_img     = ScalableBitmap(this, "edit_button", 18);
    m_select_unbind_img = ScalableBitmap(this, "unbind_selected", 18);

    m_printer_status_offline = ScalableBitmap(this, "printer_status_offline", 12);
    m_printer_status_busy    = ScalableBitmap(this, "printer_status_busy", 12);
    m_printer_status_idle    = ScalableBitmap(this, "printer_status_idle", 12);
    m_printer_status_lock    = ScalableBitmap(this, "printer_status_lock", 16);
    m_printer_in_lan         = ScalableBitmap(this, "printer_in_lan", 16);

    this->Bind(wxEVT_ENTER_WINDOW, &MachineObjectPanel::on_mouse_enter, this);
    this->Bind(wxEVT_LEAVE_WINDOW, &MachineObjectPanel::on_mouse_leave, this);
    this->Bind(wxEVT_LEFT_UP, &MachineObjectPanel::on_mouse_left_up, this);

}


MachineObjectPanel::~MachineObjectPanel() {}

void MachineObjectPanel::show_bind_dialog()
{
    if (wxGetApp().is_user_login()) {
        BindMachineDialog dlg;
        dlg.update_machine_info(m_info);
        dlg.ShowModal();
    }
}

void MachineObjectPanel::set_printer_state(PrinterState state)
{
    m_state = state;
    Refresh();
}

void MachineObjectPanel::show_edit_printer_name(bool show)
{
    m_show_edit = show;
    Refresh();
}

void MachineObjectPanel::show_printer_bind(bool show, PrinterBindState state)
{
    m_show_bind   = show;
    m_bind_state  = state;
    Refresh();
}

void MachineObjectPanel::OnPaint(wxPaintEvent &event)
{
    wxPaintDC dc(this);
    doRender(dc);
}

void MachineObjectPanel::render(wxDC &dc)
{
#ifdef __WXMSW__
    wxSize     size = GetSize();
    wxMemoryDC memdc;
    wxBitmap   bmp(size.x, size.y);
    memdc.SelectObject(bmp);
    memdc.Blit({0, 0}, size, &dc, {0, 0});

    {
        wxGCDC dc2(memdc);
        doRender(dc2);
    }

    memdc.SelectObject(wxNullBitmap);
    dc.DrawBitmap(bmp, 0, 0);
#else
    doRender(dc);
#endif
}

void MachineObjectPanel::doRender(wxDC &dc)
{
    auto   left = 10;
    wxSize size = GetSize();
    dc.SetPen(*wxTRANSPARENT_PEN);

    auto dwbitmap = m_printer_status_offline;
    if (m_state == PrinterState::IDLE) { dwbitmap = m_printer_status_idle; }
    if (m_state == PrinterState::BUSY) { dwbitmap = m_printer_status_busy; }
    if (m_state == PrinterState::OFFLINE) { dwbitmap = m_printer_status_offline; }
    if (m_state == PrinterState::LOCK) { dwbitmap = m_printer_status_lock; }
    if (m_state == PrinterState::IN_LAN) { dwbitmap = m_printer_in_lan; }

    // dc.DrawCircle(left, size.y / 2, 3);
    dc.DrawBitmap(dwbitmap.bmp(), wxPoint(left, (size.y - dwbitmap.GetBmpSize().y) / 2));

    left += dwbitmap.GetBmpSize().x + 8;
    dc.SetFont(Label::Body_13);
    dc.SetBackgroundMode(wxTRANSPARENT);
    dc.SetTextForeground(StateColor::darkModeColorFor(SELECT_MACHINE_GREY900));
    wxString dev_name = "";
    if (m_info) {
        dev_name = from_u8(m_info->dev_name);

         if (m_state == PrinterState::IN_LAN) {
             dev_name += _L("(LAN)");
         }
    }
    auto        sizet        = dc.GetTextExtent(dev_name);
    auto        text_end     = 0;

    // Second line: the printer's model, smaller and muted (empty when unknown or switched off).
    wxString model_line;
    if (m_show_model && m_info) model_line = from_u8(device_model_label(m_info));

    if (m_show_edit) {
        text_end = size.x - m_unbind_img.GetBmpSize().x - 30;
    }
    else {
        text_end = size.x - m_unbind_img.GetBmpSize().x;
    }

    wxString finally_name =  dev_name;
    if (sizet.x > (text_end - left)) {
        auto limit_width = text_end - left - dc.GetTextExtent("...").x - 15;
        for (auto i = 0; i < dev_name.length(); i++) {
            auto curr_width = dc.GetTextExtent(dev_name.substr(0, i));
            if (curr_width.x >= limit_width) {
                finally_name = dev_name.substr(0, i) + "...";
                break;
            }
        }
    }

    int name_y = (size.y - sizet.y) / 2;
    if (!model_line.empty()) {
        dc.SetFont(Label::Body_10);
        const int mh = dc.GetTextExtent("Ag").y;
        const int gap = FromDIP(1);
        const int top = (size.y - sizet.y - mh - gap) / 2;
        name_y        = top;
        wxString shown = model_line;
        const int avail = text_end - left - FromDIP(4);
        if (dc.GetTextExtent(shown).x > avail) {
            const int limit = avail - dc.GetTextExtent("...").x;
            wxString  cut;
            for (size_t i = 1; i <= model_line.length(); i++) {
                if (dc.GetTextExtent(model_line.substr(0, i)).x > limit) break;
                cut = model_line.substr(0, i);
            }
            shown = cut + "...";
        }
        dc.SetTextForeground(StateColor::darkModeColorFor(SELECT_MACHINE_GREY600));
        dc.DrawText(shown, wxPoint(left, top + sizet.y + gap));
        dc.SetFont(Label::Body_13);
        dc.SetTextForeground(StateColor::darkModeColorFor(SELECT_MACHINE_GREY900));
    }
    dc.DrawText(finally_name, wxPoint(left, name_y));


    // The pencil and log-out icons are always drawn; hovering adds the highlight frame.
    {
        if (m_hover) {
            dc.SetPen(SELECT_MACHINE_BRAND);
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.DrawRectangle(0, 0, size.x, size.y);
        }

        if (m_show_bind) {
            if (m_bind_state == ALLOW_UNBIND) {
                left = size.x - m_unbind_img.GetBmpSize().x - 6;
                dc.DrawBitmap(m_unbind_img.bmp(), left, (size.y - m_unbind_img.GetBmpSize().y) / 2);
            }
        }

        if (m_show_edit) {
            left = size.x - m_unbind_img.GetBmpSize().x - 6 - m_edit_name_img.GetBmpSize().x - 6;
            dc.DrawBitmap(m_edit_name_img.bmp(), left, (size.y - m_edit_name_img.GetBmpSize().y) / 2);
        }
    }

}

void MachineObjectPanel::set_show_model(bool show)
{
    if (m_show_model == show && GetMinSize().y > 0) return;
    m_show_model = show;
    // Row height: the normal 35 DIP, or what name + model lines need (fonts follow the system scale).
    int h = FromDIP(35);
    if (show) {
        wxClientDC dc(this);
        dc.SetFont(Label::Body_13);
        const int nh = dc.GetTextExtent("Ag").y;
        dc.SetFont(Label::Body_10);
        const int mh = dc.GetTextExtent("Ag").y;
        h = std::max(h, nh + mh + FromDIP(1) + FromDIP(8));
    }
    const wxSize sz(SELECT_MACHINE_ITEM_SIZE.x, h);
    SetMinSize(sz);
    SetMaxSize(sz);
    SetSize(sz);
    Refresh();
}

void MachineObjectPanel::update_machine_info(MachineObject *info, bool is_my_devices)
{
    m_info = info;
    m_is_my_devices = is_my_devices;
    Refresh();
}

void MachineObjectPanel::on_mouse_enter(wxMouseEvent &evt)
{
    m_hover = true;
    Refresh();
}

void MachineObjectPanel::on_mouse_leave(wxMouseEvent &evt)
{
    m_hover = false;
    Refresh();
}

void MachineObjectPanel::on_mouse_left_up(wxMouseEvent &evt)
{
    if (m_is_my_devices) {
        // show edit
        if (m_show_edit) {
            auto edit_left   = GetSize().x - m_unbind_img.GetBmpSize().x - 6 - m_edit_name_img.GetBmpSize().x - 6;
            auto edit_right  = edit_left + m_edit_name_img.GetBmpSize().x;
            auto edit_top    = (GetSize().y - m_edit_name_img.GetBmpSize().y) / 2;
            auto edit_bottom = (GetSize().y - m_edit_name_img.GetBmpSize().y) / 2 + m_edit_name_img.GetBmpSize().y;
            if ((evt.GetPosition().x >= edit_left && evt.GetPosition().x <= edit_right) && evt.GetPosition().y >= edit_top && evt.GetPosition().y <= edit_bottom) {
                wxCommandEvent event(EVT_EDIT_PRINT_NAME);
                event.SetEventObject(this);
                wxPostEvent(this, event);
                return;
            }
        }
        if (m_show_bind) {
            auto left   = GetSize().x - m_unbind_img.GetBmpSize().x - 6;
            auto right  = left + m_unbind_img.GetBmpSize().x;
            auto top    = (GetSize().y - m_unbind_img.GetBmpSize().y) / 2;
            auto bottom = (GetSize().y - m_unbind_img.GetBmpSize().y) / 2 + m_unbind_img.GetBmpSize().y;

            if ((evt.GetPosition().x >= left && evt.GetPosition().x <= right) && evt.GetPosition().y >= top && evt.GetPosition().y <= bottom) {
                wxCommandEvent event(EVT_UNBIND_MACHINE, GetId());
                event.SetEventObject(this);
                GetEventHandler()->ProcessEvent(event);
            } else {
                if (m_info) {
                    wxGetApp().mainframe->jump_to_monitor(m_info->dev_id);
                }
                //wxGetApp().mainframe->SetFocus();
                wxCommandEvent event(EVT_DISSMISS_MACHINE_LIST);
                event.SetEventObject(this->GetParent());
                wxPostEvent(this->GetParent(), event);
            }
            return;
        }
        if (m_info && m_info->is_lan_mode_printer()) {
            if (m_info->has_access_right() && m_info->is_avaliable()) {
                wxGetApp().mainframe->jump_to_monitor(m_info->dev_id);
            } else {
                wxCommandEvent event(EVT_CONNECT_LAN_PRINT);
                event.SetEventObject(this);
                wxPostEvent(this, event);
            }
        } else {
            wxGetApp().mainframe->jump_to_monitor(m_info->dev_id);
        }
    } else {
        // "Other Device": a LAN printer gets the access-code dialog, anything else the cloud bind.
        // A printer that announced "lan" recently is a LAN printer here even if a stray "cloud"
        // announcement switched it (SsdpConnectType.hpp); the decision is logged.
        DeviceManager* dev = wxGetApp().getDeviceManager();
        const bool lan = m_info && (dev ? dev->picker_offer_for(m_info, "Other Device") == SsdpConnectType::PickerOffer::AccessCode
                                        : m_info->is_lan_mode_printer());
        if (lan) {
            wxCommandEvent event(EVT_CONNECT_LAN_PRINT);
            event.SetEventObject(this);
            wxPostEvent(this, event);
        } else if (m_info) {
            wxCommandEvent event(EVT_BIND_MACHINE);
            event.SetEventObject(this);
            wxPostEvent(this, event);
        }
    }

}

SelectMachinePopup::SelectMachinePopup(wxWindow *parent)
    : PopupWindow(parent, wxBORDER_NONE | wxPU_CONTAINS_CONTROLS), m_dismiss(false)
{
#ifdef __WINDOWS__
    SetDoubleBuffered(true);
#endif //__WINDOWS__


    SetSize(SELECT_MACHINE_POPUP_SIZE);
    SetMinSize(SELECT_MACHINE_POPUP_SIZE);
    SetMaxSize(SELECT_MACHINE_POPUP_SIZE);

    Freeze();
    wxBoxSizer *m_sizer_main = new wxBoxSizer(wxVERTICAL);
    SetBackgroundColour(SELECT_MACHINE_GREY400);



    m_scrolledWindow = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, SELECT_MACHINE_LIST_SIZE, wxHSCROLL | wxVSCROLL);
    m_scrolledWindow->SetBackgroundColour(*wxWHITE);
    m_scrolledWindow->SetMinSize(SELECT_MACHINE_LIST_SIZE);
    m_scrolledWindow->SetScrollRate(0, 5);
    auto m_sizxer_scrolledWindow = new wxBoxSizer(wxVERTICAL);
    m_scrolledWindow->SetSizer(m_sizxer_scrolledWindow);
    m_scrolledWindow->Layout();
    m_sizxer_scrolledWindow->Fit(m_scrolledWindow);

#if !BBL_RELEASE_TO_PUBLIC && defined(__WINDOWS__)
	m_sizer_search_bar = new wxBoxSizer(wxVERTICAL);
	m_search_bar = new wxSearchCtrl( this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, 0 );
	m_search_bar->SetDescriptiveText(_L("Search"));
	m_search_bar->ShowSearchButton( true );
	m_search_bar->ShowCancelButton( false );
	m_sizer_search_bar->Add( m_search_bar, 1, wxALL| wxEXPAND, 1 );
	m_sizer_main->Add(m_sizer_search_bar, 0, wxALL | wxEXPAND, FromDIP(2));
	m_search_bar->Bind( wxEVT_COMMAND_TEXT_UPDATED, &SelectMachinePopup::update_machine_list, this );
#endif
    m_sort_mode           = device_sort_mode_from_string(wxGetApp().app_config->get("printer_picker_sort"));
    auto own_title        = create_title_panel(_L("My Device"), true);
    m_sizer_my_devices    = new wxBoxSizer(wxVERTICAL);
    update_sort_link();
    m_show_model          = picker_show_model_from_string(wxGetApp().app_config->get("printer_picker_show_model"));
    auto other_title      = create_title_panel(_L("Other Device"), false, true);
    update_model_link();
    m_sizer_other_devices = new wxBoxSizer(wxVERTICAL);


    m_panel_ping_code = new PinCodePanel(m_scrolledWindow, 0, wxID_ANY, wxDefaultPosition, SELECT_MACHINE_ITEM_SIZE);
    m_panel_direct_connection = new PinCodePanel(m_scrolledWindow, 1, wxID_ANY, wxDefaultPosition, SELECT_MACHINE_ITEM_SIZE);

    m_sizxer_scrolledWindow->Add(own_title, 0, wxEXPAND | wxLEFT, FromDIP(15));
    m_sizxer_scrolledWindow->Add(m_sizer_my_devices, 0, wxEXPAND, 0);
    m_sizxer_scrolledWindow->Add(m_panel_ping_code, 0, wxEXPAND, 0);
    m_sizxer_scrolledWindow->Add(m_panel_direct_connection, 0, wxEXPAND, 0);
    m_sizxer_scrolledWindow->Add(other_title, 0, wxEXPAND | wxLEFT, FromDIP(15));
    m_sizxer_scrolledWindow->Add(m_sizer_other_devices, 0, wxEXPAND, 0);

    m_sizer_main->Add(m_scrolledWindow, 0, wxALL | wxEXPAND, FromDIP(2));

    SetSizer(m_sizer_main);
    Layout();
    Thaw();

    #ifdef __APPLE__
    m_scrolledWindow->Bind(wxEVT_LEFT_UP, &SelectMachinePopup::OnLeftUp, this);
    #endif // __APPLE__

    m_refresh_timer = new wxTimer();
    m_refresh_timer->SetOwner(this);
    Bind(EVT_UPDATE_USER_MACHINE_LIST, &SelectMachinePopup::update_machine_list, this);
    Bind(wxEVT_TIMER, &SelectMachinePopup::on_timer, this);
    Bind(EVT_DISSMISS_MACHINE_LIST, &SelectMachinePopup::on_dissmiss_win, this);
}

SelectMachinePopup::~SelectMachinePopup() { delete m_refresh_timer;}

void SelectMachinePopup::Popup(wxWindow *WXUNUSED(focus))
{
    BOOST_LOG_TRIVIAL(trace) << "get_print_info: start";
    start_ssdp(true);
    if (m_refresh_timer) {
        m_refresh_timer->Stop();
        m_refresh_timer->Start(MACHINE_LIST_REFRESH_INTERVAL);
    }

    if (wxGetApp().is_user_login()) {
        if (!get_print_info_thread) {
            get_print_info_thread = new boost::thread(Slic3r::create_thread([this, token = std::weak_ptr<int>(m_token)] {
                NetworkAgent* agent = wxGetApp().getAgent();
                unsigned int http_code = 0;
                std::string body;
                // A thread body: the agent can be gone (no plug-in) and the plug-in can throw, and either
                // would take the whole slicer down (std::terminate / null dereference).
                int result = -1;
                try {
                    if (agent)
                        result = agent->get_user_print_info(&http_code, &body);
                } catch (...) {
                    BOOST_LOG_TRIVIAL(error) << "get_user_print_info threw";
                }
                CallAfter([token, this, result, body]() {
                    if (token.expired()) {return;}
                    if (result == 0) {
                        m_print_info = body;
                    }
                    else {
                        m_print_info = "";
                    }
                    wxCommandEvent event(EVT_UPDATE_USER_MACHINE_LIST);
                    event.SetEventObject(this);
                    wxPostEvent(this, event);
                });
            }));
        }
    }

    wxPostEvent(this, wxTimerEvent());
    PopupWindow::Popup();
}

void SelectMachinePopup::OnDismiss()
{
    BOOST_LOG_TRIVIAL(trace) << "get_print_info: dismiss";
    start_ssdp(false);
    m_dismiss = true;

    if (m_refresh_timer) {
        m_refresh_timer->Stop();
    }
    if (get_print_info_thread) {
        if (get_print_info_thread->joinable()) {
            get_print_info_thread->join();
            delete get_print_info_thread;
            get_print_info_thread = nullptr;
        }
    }

    wxCommandEvent event(EVT_FINISHED_UPDATE_MACHINE_LIST);
    event.SetEventObject(this);
    wxPostEvent(this, event);
}

bool SelectMachinePopup::ProcessLeftDown(wxMouseEvent &event) {
    return PopupWindow::ProcessLeftDown(event);
}

bool SelectMachinePopup::Show(bool show) {
    if (show) {
        for (int i = 0; i < m_user_list_machine_panel.size(); i++) {
            m_user_list_machine_panel[i]->mPanel->update_machine_info(nullptr);
            m_user_list_machine_panel[i]->mPanel->Hide();
        }

         for (int j = 0; j < m_other_list_machine_panel.size(); j++) {
            m_other_list_machine_panel[j]->mPanel->update_machine_info(nullptr);
            m_other_list_machine_panel[j]->mPanel->Hide();
        }
    }
    return PopupWindow::Show(show);
}

wxWindow *SelectMachinePopup::create_title_panel(wxString text, bool with_sort, bool with_model_toggle)
{
    auto m_panel_title_own = new wxWindow(m_scrolledWindow, wxID_ANY, wxDefaultPosition, SELECT_MACHINE_ITEM_SIZE, wxTAB_TRAVERSAL);
    m_panel_title_own->SetBackgroundColour(*wxWHITE);

    wxBoxSizer *m_sizer_title_own = new wxBoxSizer(wxHORIZONTAL);

    auto m_title_own = new wxStaticText(m_panel_title_own, wxID_ANY, text, wxDefaultPosition, wxDefaultSize, 0);
    m_title_own->Wrap(-1);
    m_sizer_title_own->Add(m_title_own, 0, wxALIGN_CENTER, 0);

    wxBoxSizer *m_sizer_line_own = new wxBoxSizer(wxHORIZONTAL);

    auto m_panel_line_own = new wxPanel(m_panel_title_own, wxID_ANY, wxDefaultPosition,
                                        wxSize(with_sort ? FromDIP(20) : SELECT_MACHINE_ITEM_SIZE.x, FromDIP(1)), wxTAB_TRAVERSAL);
    m_panel_line_own->SetBackgroundColour(SELECT_MACHINE_GREY400);

    m_sizer_line_own->Add(m_panel_line_own, 0, wxALIGN_CENTER, 0);
    m_sizer_title_own->Add(0, 0, 0, wxLEFT, FromDIP(10));
    m_sizer_title_own->Add(m_sizer_line_own, 1, wxEXPAND | wxRIGHT, FromDIP(10));

    if (with_sort) {
        m_sort_link = new wxStaticText(m_panel_title_own, wxID_ANY, wxEmptyString);
        wxFont f = m_sort_link->GetFont();
        f.SetUnderlined(true);
        m_sort_link->SetFont(f);
        m_sort_link->SetForegroundColour(StateColor::darkModeColorFor("#009789"));
        m_sort_link->SetCursor(wxCURSOR_HAND);
        m_sort_link->SetToolTip(_L("Click to change how the printers are ordered: by name, by status or by model."));
        m_sizer_title_own->Add(m_sort_link, 0, wxALIGN_CENTER | wxRIGHT, FromDIP(10));
#ifndef __APPLE__
        m_sort_link->Bind(wxEVT_LEFT_UP, [this](wxMouseEvent &) { cycle_sort(); });
#endif
    }

    if (with_model_toggle) {
        m_model_link = new wxStaticText(m_panel_title_own, wxID_ANY, wxEmptyString);
        wxFont f = m_model_link->GetFont();
        f.SetUnderlined(true);
        m_model_link->SetFont(f);
        m_model_link->SetForegroundColour(StateColor::darkModeColorFor("#009789"));
        m_model_link->SetCursor(wxCURSOR_HAND);
        m_model_link->SetToolTip(_L("Show or hide each printer's model under its name, in both lists."));
        m_sizer_title_own->Add(m_model_link, 0, wxALIGN_CENTER | wxRIGHT, FromDIP(10));
#ifndef __APPLE__
        m_model_link->Bind(wxEVT_LEFT_UP, [this](wxMouseEvent &) { toggle_show_model(); });
#endif
    }

    m_panel_title_own->SetSizer(m_sizer_title_own);
    m_panel_title_own->Layout();
    return m_panel_title_own;
}

namespace {
// What the sort needs from a printer row (see PopupDeviceSort.hpp for the order).
DeviceSortKey device_sort_key(const std::string &dev_id, MachineObject *mobj)
{
    DeviceSortKey k;
    k.dev_id = dev_id;
    k.name   = mobj->dev_name;
    k.model  = mobj->printer_type;
    if (!mobj->is_online())
        k.status_rank = 3;
    else if (mobj->is_lan_mode_printer() && !(mobj->has_access_right() && mobj->is_avaliable()))
        k.status_rank = 2;
    else if (mobj->is_in_printing())
        k.status_rank = 1;
    return k;
}

std::vector<std::pair<std::string, MachineObject *>> sorted_machines(const std::map<std::string, MachineObject *> &list, DeviceSortMode mode)
{
    std::vector<std::pair<DeviceSortKey, MachineObject *>> keyed;
    for (const auto &it : list)
        if (it.second) keyed.emplace_back(device_sort_key(it.first, it.second), it.second);
    std::sort(keyed.begin(), keyed.end(), [mode](const auto &a, const auto &b) { return device_sort_less(mode, a.first, b.first); });
    std::vector<std::pair<std::string, MachineObject *>> out;
    for (const auto &k : keyed) out.emplace_back(k.first.dev_id, k.second);
    return out;
}
} // namespace

void SelectMachinePopup::update_sort_link()
{
    if (!m_sort_link) return;
    wxString name = _L("Name");
    if (m_sort_mode == DeviceSortMode::Status) name = _L("Status, Name");
    else if (m_sort_mode == DeviceSortMode::Model) name = _L("Model, Name");
    m_sort_link->SetLabel(wxString::Format("%s: %s", _L("Sort"), name));
    if (wxWindow *p = m_sort_link->GetParent()) p->Layout();
}

void SelectMachinePopup::update_model_link()
{
    if (!m_model_link) return;
    m_model_link->SetLabel(wxString::Format("%s: %s", _L("Model"), m_show_model ? _L("On") : _L("Off")));
    if (wxWindow *p = m_model_link->GetParent()) p->Layout();
}

void SelectMachinePopup::toggle_show_model()
{
    m_show_model = !m_show_model;
    wxGetApp().app_config->set("printer_picker_show_model", m_show_model ? "true" : "false");
    update_model_link();
    update_user_devices();
    update_other_devices();
    if (m_scrolledWindow) {
        m_scrolledWindow->Layout();
        m_scrolledWindow->FitInside();
    }
}

void SelectMachinePopup::cycle_sort()
{
    m_sort_mode = device_sort_next_mode(m_sort_mode);
    wxGetApp().app_config->set("printer_picker_sort", device_sort_mode_to_string(m_sort_mode));
    update_sort_link();
    update_user_devices();
    update_other_devices();
}

void SelectMachinePopup::on_timer(wxTimerEvent &event)
{
    BOOST_LOG_TRIVIAL(trace) << "SelectMachinePopup on_timer";
    wxGetApp().reset_to_active();
    wxCommandEvent user_event(EVT_UPDATE_USER_MACHINE_LIST);
    user_event.SetEventObject(this);
    wxPostEvent(this, user_event);
}

void SelectMachinePopup::update_other_devices()
{
    DeviceManager* dev = wxGetApp().getDeviceManager();
    if (!dev) return;
    m_free_machine_list = dev->get_local_machine_list();

    BOOST_LOG_TRIVIAL(trace) << "SelectMachinePopup update_other_devices start";
    this->Freeze();
    m_scrolledWindow->Freeze();
    int i = 0;

    for (auto &elem : sorted_machines(m_free_machine_list, m_sort_mode)) {
        MachineObject *     mobj = elem.second;
        // Bind state empty or "occupied" hides a printer; signed out, a printer that is not in LAN
        // mode is not hidden either - the access code is the way in (SsdpConnectType.hpp).
        const SsdpConnectType::OtherEntry entry =
            SsdpConnectType::other_devices_entry(wxGetApp().is_user_login(), mobj->is_lan_mode_printer(), mobj->is_avaliable());
        if (entry == SsdpConnectType::OtherEntry::Hide) continue;

        /* do not show printer in my list */
        auto it = m_bind_machine_list.find(mobj->dev_id);
        if (it != m_bind_machine_list.end())
            continue;

        MachineObjectPanel* op = nullptr;
        if (i < m_other_list_machine_panel.size()) {
            op = m_other_list_machine_panel[i]->mPanel;
        } else {
            op = new MachineObjectPanel(m_scrolledWindow, wxID_ANY);
            wire_panel(op);
            MachinePanel* mpanel = new MachinePanel();
            mpanel->mIndex = wxString::Format("%d", i);
            mpanel->mPanel = op;
            m_other_list_machine_panel.push_back(mpanel);
            m_sizer_other_devices->Add(op, 0, wxEXPAND, 0);
        }
#if !BBL_RELEASE_TO_PUBLIC && defined(__WINDOWS__)
        if (!search_for_printer(mobj)) {
            op->Hide();
        }
        else {
            op->Show();
        }
#else
        op->Show();
#endif
        i++;

        op->set_show_model(m_show_model);
        op->update_machine_info(mobj);

        if (entry == SsdpConnectType::OtherEntry::Lan) {
            op->show_edit_printer_name(false);
            op->show_printer_bind(false, PrinterBindState::NONE);
            if (mobj->has_access_right()) {
                op->set_printer_state(PrinterState::IN_LAN);
            } else {
                op->set_printer_state(PrinterState::LOCK);
            }
        } else {
            op->show_edit_printer_name(false);
            op->show_printer_bind(true, PrinterBindState::ALLOW_BIND);
            if (mobj->is_in_printing()) {
                op->set_printer_state(PrinterState::BUSY);
            } else {
                op->SetToolTip(_L("Online"));
                op->set_printer_state(IDLE);
            }
        }
    }

    for (int j = i; j < m_other_list_machine_panel.size(); j++) {
        m_other_list_machine_panel[j]->mPanel->update_machine_info(nullptr);
        m_other_list_machine_panel[j]->mPanel->Hide();
    }

    if (m_placeholder_panel != nullptr) {
        m_scrolledWindow->RemoveChild(m_placeholder_panel);
        m_placeholder_panel->Destroy();
        m_placeholder_panel = nullptr;
        m_firewall_link     = nullptr; // was a child of the panel
        m_setup_link        = nullptr;
        m_refresh_link      = nullptr;
    }

    const bool firewall_link = FirewallCheckDialog::supported();
    m_placeholder_panel = new wxWindow(m_scrolledWindow, wxID_ANY, wxDefaultPosition, wxSize(-1, FromDIP(firewall_link ? 74 : 50)));
    wxBoxSizer* placeholder_sizer = new wxBoxSizer(wxVERTICAL);

    m_hyperlink = new wxHyperlinkCtrl(m_placeholder_panel, wxID_ANY, _L("Can't find my devices?"), wxT("https://wiki.bambulab.com/en/software/bambu-studio/failed-to-connect-printer"), wxDefaultPosition, wxDefaultSize, wxHL_DEFAULT_STYLE);
    m_hyperlink->SetNormalColour(StateColor::darkModeColorFor("#009789"));
    placeholder_sizer->Add(m_hyperlink, 0, wxALIGN_CENTER | wxALL, 5);

    // The most common reason a LAN printer is missing here: Windows Firewall dropping its
    // discovery broadcasts (UDP 2021/1990). Clicks are routed through OnLeftUp like the link above.
    if (firewall_link) {
        m_firewall_link = new wxStaticText(m_placeholder_panel, wxID_ANY, _L("Check Windows Firewall"));
        wxFont f = m_firewall_link->GetFont();
        f.SetUnderlined(true);
        m_firewall_link->SetFont(f);
        m_firewall_link->SetForegroundColour(StateColor::darkModeColorFor("#009789"));
        m_firewall_link->SetCursor(wxCURSOR_HAND);
        placeholder_sizer->Add(m_firewall_link, 0, wxALIGN_CENTER | wxLEFT | wxRIGHT | wxBOTTOM, 5);
    }

    // A printer that switched between LAN-only and cloud mode (or was bound or unbound) while the
    // app ran can be missing here until the next sign-in; this asks again without one.
    m_refresh_link = new wxStaticText(m_placeholder_panel, wxID_ANY, _L("Refresh printers"));
    {
        wxFont f = m_refresh_link->GetFont();
        f.SetUnderlined(true);
        m_refresh_link->SetFont(f);
    }
    m_refresh_link->SetForegroundColour(StateColor::darkModeColorFor("#009789"));
    m_refresh_link->SetCursor(wxCURSOR_HAND);
    m_refresh_link->SetToolTip(_L("Search the network again and reload the printers of your account, without signing out."));
    placeholder_sizer->Add(m_refresh_link, 0, wxALIGN_CENTER | wxLEFT | wxRIGHT | wxBOTTOM, 5);

    // What a Bambu Lab printer needs to show up and connect (the first-time notice's checklist).
    m_setup_link = new wxStaticText(m_placeholder_panel, wxID_ANY, _L("Bambu printer setup"));
    {
        wxFont f = m_setup_link->GetFont();
        f.SetUnderlined(true);
        m_setup_link->SetFont(f);
    }
    m_setup_link->SetForegroundColour(StateColor::darkModeColorFor("#009789"));
    m_setup_link->SetCursor(wxCURSOR_HAND);
    placeholder_sizer->Add(m_setup_link, 0, wxALIGN_CENTER | wxLEFT | wxRIGHT | wxBOTTOM, 5);


    m_placeholder_panel->SetSizer(placeholder_sizer);
    m_placeholder_panel->Layout();
    placeholder_sizer->Fit(m_placeholder_panel);

    m_placeholder_panel->SetBackgroundColour(StateColor::darkModeColorFor(*wxWHITE));
    m_sizer_other_devices->Add(m_placeholder_panel, 0, wxEXPAND, 0);

    //m_sizer_other_devices->Layout();
    if(m_other_devices_count != i) {
		m_scrolledWindow->Fit();
    }
    m_scrolledWindow->Layout();
	m_scrolledWindow->Thaw();
	Layout();
	Fit();
	this->Thaw();
    m_other_devices_count = i;
    BOOST_LOG_TRIVIAL(trace) << "SelectMachinePopup update_other_devices end";
}

void SelectMachinePopup::update_user_devices()
{
    Slic3r::DeviceManager* dev = Slic3r::GUI::wxGetApp().getDeviceManager();
    if (!dev) return;

    if (!m_print_info.empty()) {
        dev->parse_user_print_info(m_print_info);
        m_print_info = "";
    }

    m_bind_machine_list.clear();
    m_bind_machine_list = dev->get_my_machine_list();

    // Natural name order by default; a click on the title's sort link changes it (PopupDeviceSort.hpp).
    const auto user_machine_list = sorted_machines(m_bind_machine_list, m_sort_mode);

    BOOST_LOG_TRIVIAL(trace) << "SelectMachinePopup update_machine_list start";
    this->Freeze();
    m_scrolledWindow->Freeze();
    int i = 0;

    for (auto& elem : user_machine_list) {
        MachineObject* mobj = elem.second;
        MachineObjectPanel* op = nullptr;
        if (i < m_user_list_machine_panel.size()) {
            op = m_user_list_machine_panel[i]->mPanel;
#if !BBL_RELEASE_TO_PUBLIC && defined(__WINDOWS__)
			if (!search_for_printer(mobj)) {
				op->Hide();
			} else {
                op->Show();
            }
#else
            op->Show();
#endif
        } else {
            op = new MachineObjectPanel(m_scrolledWindow, wxID_ANY);
            wire_panel(op);
            MachinePanel* mpanel = new MachinePanel();
            mpanel->mIndex = wxString::Format("%d", i);
            mpanel->mPanel = op;
            m_user_list_machine_panel.push_back(mpanel);
            m_sizer_my_devices->Add(op, 0, wxEXPAND, 0);
        }
        i++;
        op->set_show_model(m_show_model);
        op->update_machine_info(mobj, true);
        //set in lan
        if (mobj->is_lan_mode_printer()) {
            // Rows are reused: reset what the previous printer in this slot showed.
            op->show_printer_bind(false, PrinterBindState::NONE);
            op->show_edit_printer_name(false);
            const bool online = mobj->is_online();
            const RowEditIcons icons = edit_icons_for_row(true, online, mobj->has_access_right(), mobj->is_avaliable());
            // The pencil edits the name and the saved access code, so a refused (LOCK) or
            // unreachable printer can get its code re-entered here. Log-out stays where it was.
            op->show_edit_printer_name(icons.pencil);
            if (!online) {
                op->set_printer_state(PrinterState::OFFLINE);
                op->SetToolTip(_L("Offline"));
            }
            else if (mobj->has_access_right() && mobj->is_avaliable()) {
                op->set_printer_state(PrinterState::IN_LAN);
                if (icons.logout)
                    op->show_printer_bind(true, PrinterBindState::ALLOW_UNBIND);
                op->SetToolTip(_L("Online"));
            }
            else {
                op->set_printer_state(PrinterState::LOCK);
            }
        }
        else {
            op->show_printer_bind(true, PrinterBindState::ALLOW_UNBIND);

            if (!mobj->is_online()) {
                op->SetToolTip(_L("Offline"));
                op->set_printer_state(PrinterState::OFFLINE);
            }
            else {
                op->show_edit_printer_name(true);
                op->show_printer_bind(true, PrinterBindState::ALLOW_UNBIND);
                if (mobj->is_in_printing()) {
                    op->SetToolTip(_L("Busy"));
                    op->set_printer_state(PrinterState::BUSY);
                }
                else {
                    op->SetToolTip(_L("Online"));
                    op->set_printer_state(PrinterState::IDLE);
                }
            }
        }
    }

    for (int j = i; j < m_user_list_machine_panel.size(); j++) {
        m_user_list_machine_panel[j]->mPanel->update_machine_info(nullptr);
        m_user_list_machine_panel[j]->mPanel->Hide();
    }
    //m_sizer_my_devices->Layout();

    if (m_my_devices_count != i) {
		m_scrolledWindow->Fit();
    }
    m_scrolledWindow->Layout();
    m_scrolledWindow->Thaw();
	Layout();
	Fit();
	this->Thaw();
    m_my_devices_count = i;
}

bool SelectMachinePopup::search_for_printer(MachineObject* obj)
{
	std::string search_text = std::string((m_search_bar->GetValue()).mb_str());
	if (search_text.empty()) {
		return true;
	}
	auto name = obj->dev_name;
	auto ip = obj->dev_ip;
	auto name_it = name.find(search_text);
	auto ip_it = ip.find(search_text);
	if ((name_it != std::string::npos)||(ip_it != std::string::npos)) {
		return true;
    }

    return false;
}

void SelectMachinePopup::on_dissmiss_win(wxCommandEvent &event)
{
    Dismiss();
}

void SelectMachinePopup::update_machine_list(wxCommandEvent &event)
{
    update_user_devices();
    update_other_devices();
    BOOST_LOG_TRIVIAL(trace) << "SelectMachinePopup update_machine_list end";
}

void SelectMachinePopup::on_refresh_printers()
{
    DeviceManager* dev = wxGetApp().getDeviceManager();
    if (!dev) return;
    auto token = std::weak_ptr<int>(m_token);
    const bool started = dev->refresh_printers("printer picker", [this, token]() {
        if (token.expired()) return;
        wxCommandEvent event(EVT_UPDATE_USER_MACHINE_LIST);
        event.SetEventObject(this);
        wxPostEvent(this, event);
    });
    if (started && m_refresh_link)
        m_refresh_link->SetLabel(_L("Refreshing printers..."));
}

void SelectMachinePopup::start_ssdp(bool start)
{
    return;
    //if (wxGetApp().getAgent()) { wxGetApp().getAgent()->start_discovery(true, start); }
}

namespace {
// Clears a flag on scope exit, so a dialog that throws or returns early never leaves it set.
struct PanelDialogOpenGuard
{
    bool& flag;
    explicit PanelDialogOpenGuard(bool& f) : flag(f) { flag = true; }
    ~PanelDialogOpenGuard() { flag = false; }
};
} // namespace

void SelectMachinePopup::wire_panel(MachineObjectPanel *op)
{
    op->Bind(EVT_CONNECT_LAN_PRINT, [this, op](wxCommandEvent &) { on_panel_connect_lan(op->machine_info()); });
    op->Bind(EVT_BIND_MACHINE, [this, op](wxCommandEvent &) { on_panel_bind(op->machine_info()); });
    op->Bind(EVT_UNBIND_MACHINE, [this, op](wxCommandEvent &) { on_panel_unbind(op->machine_info()); });
    op->Bind(EVT_EDIT_PRINT_NAME, [this, op](wxCommandEvent &) { on_panel_edit_name(op->machine_info()); });
}

void SelectMachinePopup::on_panel_connect_lan(MachineObject *mobj)
{
    if (!mobj || m_panel_dialog_open || !mobj->is_lan_mode_printer())
        return;
    PanelDialogOpenGuard open(m_panel_dialog_open);
    ConnectPrinterDialog dlg(wxGetApp().mainframe, wxID_ANY, _L("Input access code"));
    dlg.set_machine_object(mobj);
    if (dlg.ShowModal() == wxID_OK) {
        wxGetApp().mainframe->jump_to_monitor(mobj->dev_id);
    }
}

void SelectMachinePopup::on_panel_bind(MachineObject *mobj)
{
    if (!mobj || m_panel_dialog_open)
        return;
    PanelDialogOpenGuard open(m_panel_dialog_open);
    BindMachineDialog dlg;
    dlg.update_machine_info(mobj);
    if (dlg.ShowModal() == wxID_OK) { wxGetApp().mainframe->jump_to_monitor(mobj->dev_id); }
}

void SelectMachinePopup::on_panel_unbind(MachineObject *mobj)
{
    DeviceManager* dev = wxGetApp().getDeviceManager();
    if (!mobj || !dev || m_panel_dialog_open)
        return;
    PanelDialogOpenGuard open(m_panel_dialog_open);
    if (mobj->is_lan_mode_printer()) {
        // A LAN printer: forget its access code ("log out" of the printer).
        dev->set_selected_machine("");
        AppConfig* config = wxGetApp().app_config;
        if (config) {
            config->erase_local_machine(mobj->dev_id);
        }
        mobj->set_access_code("");
        mobj->erase_user_access_code();

        MessageDialog msg_wingow(nullptr, _L("Log out successful."), "", wxAPPLY | wxOK);
        msg_wingow.ShowModal();
    } else {
        UnBindMachineDialog dlg;
        dlg.update_machine_info(mobj);
        if (dlg.ShowModal() == wxID_OK) {
            dev->set_selected_machine("");
        }
    }
}

void SelectMachinePopup::on_panel_edit_name(MachineObject *mobj)
{
    if (!mobj || m_panel_dialog_open)
        return;
    PanelDialogOpenGuard open(m_panel_dialog_open);
    EditDevNameDialog dlg;
    dlg.set_machine_obj(mobj);
    dlg.ShowModal();
}

void open_printer_edit_dialog(const std::string &dev_id)
{
    DeviceManager *dev = wxGetApp().getDeviceManager();
    if (!dev || dev_id.empty())
        return;
    MachineObject *obj = dev->get_my_machine(dev_id);
    if (!obj)
        obj = dev->get_local_machine(dev_id);
    if (!obj) {
        BOOST_LOG_TRIVIAL(info) << "edit printer: dev_id=" << dev_id << " is not known any more";
        return;
    }
    // One at a time: a second click on the notice while the dialog is open does nothing.
    static bool open = false;
    if (open)
        return;
    open = true;
    EditDevNameDialog dlg;
    dlg.set_machine_obj(obj);
    dlg.ShowModal();
    open = false;
}

void SelectMachinePopup::OnLeftUp(wxMouseEvent &event)
{
    auto mouse_pos = ClientToScreen(event.GetPosition());
    auto wxscroll_win_pos = m_scrolledWindow->ClientToScreen(wxPoint(0, 0));

    if (mouse_pos.x > wxscroll_win_pos.x && mouse_pos.y > wxscroll_win_pos.y && mouse_pos.x < (wxscroll_win_pos.x + m_scrolledWindow->GetSize().x) &&
        mouse_pos.y < (wxscroll_win_pos.y + m_scrolledWindow->GetSize().y)) {

        for (MachinePanel* p : m_user_list_machine_panel) {
            auto p_rect = p->mPanel->ClientToScreen(wxPoint(0, 0));
            if (mouse_pos.x > p_rect.x && mouse_pos.y > p_rect.y && mouse_pos.x < (p_rect.x + p->mPanel->GetSize().x) && mouse_pos.y < (p_rect.y + p->mPanel->GetSize().y)) {
                wxMouseEvent event(wxEVT_LEFT_UP);
                auto         tag_pos = p->mPanel->ScreenToClient(mouse_pos);
                event.SetPosition(tag_pos);
                event.SetEventObject(p->mPanel);
                wxPostEvent(p->mPanel, event);
            }
        }

        for (MachinePanel* p : m_other_list_machine_panel) {
            auto p_rect = p->mPanel->ClientToScreen(wxPoint(0, 0));
            if (mouse_pos.x > p_rect.x && mouse_pos.y > p_rect.y && mouse_pos.x < (p_rect.x + p->mPanel->GetSize().x) && mouse_pos.y < (p_rect.y + p->mPanel->GetSize().y)) {
                wxMouseEvent event(wxEVT_LEFT_UP);
                auto         tag_pos = p->mPanel->ScreenToClient(mouse_pos);
                event.SetPosition(tag_pos);
                event.SetEventObject(p->mPanel);
                wxPostEvent(p->mPanel, event);
            }
        }

        //pin code
        auto pc_rect = m_panel_ping_code->ClientToScreen(wxPoint(0, 0));
        if (mouse_pos.x > pc_rect.x && mouse_pos.y > pc_rect.y && mouse_pos.x < (pc_rect.x + m_panel_ping_code->GetSize().x) && mouse_pos.y < (pc_rect.y + m_panel_ping_code->GetSize().y)) {
            wxGetApp().popup_ping_bind_dialog();
        }

        //bind with access code
        auto dc_rect = m_panel_direct_connection->ClientToScreen(wxPoint(0, 0));
        if (mouse_pos.x > dc_rect.x && mouse_pos.y > dc_rect.y && mouse_pos.x < (dc_rect.x + m_panel_direct_connection->GetSize().x) && mouse_pos.y < (dc_rect.y + m_panel_direct_connection->GetSize().y)) {
            InputIpAddressDialog dlgo;
            dlgo.ShowModal();
        }

        //hyper link
        auto h_rect = m_hyperlink->ClientToScreen(wxPoint(0, 0));
        if (mouse_pos.x > h_rect.x && mouse_pos.y > h_rect.y && mouse_pos.x < (h_rect.x + m_hyperlink->GetSize().x) && mouse_pos.y < (h_rect.y + m_hyperlink->GetSize().y)) {
          Slic3r::GUI::launch_default_browser(wxT("https://wiki.bambulab.com/en/software/bambu-studio/failed-to-connect-printer"));
        }

        //firewall check (Windows)
        if (m_firewall_link != nullptr) {
            auto f_rect = m_firewall_link->ClientToScreen(wxPoint(0, 0));
            if (mouse_pos.x > f_rect.x && mouse_pos.y > f_rect.y && mouse_pos.x < (f_rect.x + m_firewall_link->GetSize().x) &&
                mouse_pos.y < (f_rect.y + m_firewall_link->GetSize().y)) {
                Dismiss();
                wxGetApp().CallAfter([]() { FirewallCheckDialog::show_modal(wxGetApp().mainframe); });
            }
        }

        //Sort order
        if (m_sort_link != nullptr) {
            auto o_rect = m_sort_link->ClientToScreen(wxPoint(0, 0));
            if (mouse_pos.x > o_rect.x && mouse_pos.y > o_rect.y && mouse_pos.x < (o_rect.x + m_sort_link->GetSize().x) &&
                mouse_pos.y < (o_rect.y + m_sort_link->GetSize().y)) {
                cycle_sort();
                return;
            }
        }

        //Show model toggle
        if (m_model_link != nullptr) {
            auto m_rect = m_model_link->ClientToScreen(wxPoint(0, 0));
            if (mouse_pos.x > m_rect.x && mouse_pos.y > m_rect.y && mouse_pos.x < (m_rect.x + m_model_link->GetSize().x) &&
                mouse_pos.y < (m_rect.y + m_model_link->GetSize().y)) {
                toggle_show_model();
                return;
            }
        }

        //Refresh printers
        if (m_refresh_link != nullptr) {
            auto r_rect = m_refresh_link->ClientToScreen(wxPoint(0, 0));
            if (mouse_pos.x > r_rect.x && mouse_pos.y > r_rect.y && mouse_pos.x < (r_rect.x + m_refresh_link->GetSize().x) &&
                mouse_pos.y < (r_rect.y + m_refresh_link->GetSize().y)) {
                on_refresh_printers();
                return;
            }
        }

        //Bambu printer setup checklist
        if (m_setup_link != nullptr) {
            auto s_rect = m_setup_link->ClientToScreen(wxPoint(0, 0));
            if (mouse_pos.x > s_rect.x && mouse_pos.y > s_rect.y && mouse_pos.x < (s_rect.x + m_setup_link->GetSize().x) &&
                mouse_pos.y < (s_rect.y + m_setup_link->GetSize().y)) {
                Dismiss();
                wxGetApp().CallAfter([]() { BambuSetupNoticeDialog::show_modal(wxGetApp().mainframe); });
            }
        }
    }
}

EditDevNameDialog::EditDevNameDialog(Plater *plater /*= nullptr*/)
    : DPIDialog(static_cast<wxWindow *>(wxGetApp().mainframe), wxID_ANY, _L("Modifying the device name"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
{
    SetBackgroundColour(*wxWHITE);
    wxBoxSizer *m_sizer_main = new wxBoxSizer(wxVERTICAL);
    auto        m_line_top   = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(-1, 1), wxTAB_TRAVERSAL);
    m_line_top->SetBackgroundColour(wxColour(166, 169, 170));
    m_sizer_main->Add(m_line_top, 0, wxEXPAND, 0);
    m_sizer_main->Add(0, 0, 0, wxTOP, FromDIP(38));
    // The two labels and the access code field are shown for a LAN-mode printer only (set_machine_obj).
    m_name_label = new wxStaticText(this, wxID_ANY, _L("Printer name"));
    m_name_label->SetFont(::Label::Body_13);
    m_name_label->Hide();
    m_sizer_main->Add(m_name_label, 0, wxLEFT | wxRIGHT, FromDIP(40));
    m_textCtr = new ::TextInput(this, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(260), FromDIP(40)), wxTE_PROCESS_ENTER);
    m_textCtr->GetTextCtrl()->SetSize(wxSize(-1, FromDIP(22)));
    m_textCtr->SetMinSize(wxSize(FromDIP(260), FromDIP(40)));
    m_sizer_main->Add(m_textCtr, 0, wxALIGN_CENTER_HORIZONTAL | wxLEFT | wxRIGHT, FromDIP(40));

    m_code_label = new wxStaticText(this, wxID_ANY, _L("Access code (shown on the printer's screen)"));
    m_code_label->SetFont(::Label::Body_13);
    m_code_label->Hide();
    m_sizer_main->Add(0, 0, 0, wxTOP, FromDIP(8));
    m_sizer_main->Add(m_code_label, 0, wxLEFT | wxRIGHT, FromDIP(40));
    m_codeCtr = new ::TextInput(this, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(260), FromDIP(40)), wxTE_PROCESS_ENTER);
    m_codeCtr->GetTextCtrl()->SetSize(wxSize(-1, FromDIP(22)));
    m_codeCtr->SetMinSize(wxSize(FromDIP(260), FromDIP(40)));
    m_codeCtr->Hide();
    m_sizer_main->Add(m_codeCtr, 0, wxALIGN_CENTER_HORIZONTAL | wxLEFT | wxRIGHT, FromDIP(40));

    m_static_valid = new wxStaticText(this, wxID_ANY, wxT(""), wxDefaultPosition, wxDefaultSize, 0);
    m_static_valid->Wrap(-1);
    m_static_valid->SetFont(::Label::Body_13);
    m_static_valid->SetForegroundColour(wxColour(255, 111, 0));
    m_sizer_main->Add(m_static_valid, 0, wxALIGN_CENTER_HORIZONTAL | wxTOP | wxLEFT | wxRIGHT, FromDIP(10));


    m_button_confirm = new Button(this, _L("Confirm"));
    StateColor btn_bg_green(std::pair<wxColour, int>(wxColour(0, 137, 123), StateColor::Pressed), std::pair<wxColour, int>(wxColour(0, 150, 136), StateColor::Normal));
    m_button_confirm->SetBackgroundColor(btn_bg_green);
    m_button_confirm->SetBorderColor(wxColour(0, 150, 136));
    m_button_confirm->SetTextColor(wxColour(255, 255, 255));
    m_button_confirm->SetSize(wxSize(FromDIP(72), FromDIP(24)));
    m_button_confirm->SetMinSize(wxSize(FromDIP(72), FromDIP(24)));
    m_button_confirm->SetCornerRadius(FromDIP(12));
    m_button_confirm->Bind(wxEVT_BUTTON, &EditDevNameDialog::on_edit_name, this);

    m_sizer_main->Add(m_button_confirm, 0, wxALIGN_CENTER_HORIZONTAL | wxTOP, FromDIP(10));
    m_sizer_main->Add(0, 0, 0, wxBOTTOM, FromDIP(38));

    SetSizer(m_sizer_main);
    Layout();
    Fit();
    Centre(wxBOTH);
    wxGetApp().UpdateDlgDarkUI(this);
}

EditDevNameDialog::~EditDevNameDialog() {}

void EditDevNameDialog::set_machine_obj(MachineObject *obj)
{
    m_info = obj;
    if (m_info)
        m_textCtr->GetTextCtrl()->SetValue(from_u8(m_info->dev_name));
    // A LAN-mode printer: its name and its access code in one dialog. The saved code is shown as
    // it is, so it can be compared with the one on the printer's screen.
    const bool lan = m_info && m_info->is_lan_mode_printer();
    m_name_label->Show(lan);
    m_code_label->Show(lan);
    m_codeCtr->Show(lan);
    if (lan) {
        SetTitle(_L("Edit printer"));
        m_codeCtr->GetTextCtrl()->SetValue(from_u8(m_info->get_access_code()));
    }
    Layout();
    Fit();
    Centre(wxBOTH);
}

void EditDevNameDialog::on_dpi_changed(const wxRect &suggested_rect)
{
    m_button_confirm->SetSize(wxSize(FromDIP(72), FromDIP(24)));
    m_button_confirm->SetMinSize(wxSize(FromDIP(72), FromDIP(24)));
}

void EditDevNameDialog::on_edit_name(wxCommandEvent &e)
{
    m_static_valid->SetLabel(wxEmptyString);
    auto     m_valid_type = Valid;
    wxString info_line;
    auto     new_dev_name = m_textCtr->GetTextCtrl()->GetValue();

    const char *      unusable_symbols = "<>[]:/\\|?*\"";
    const std::string unusable_suffix  = PresetCollection::get_suffix_modified();

    for (size_t i = 0; i < std::strlen(unusable_symbols); i++) {
        if (new_dev_name.find_first_of(unusable_symbols[i]) != std::string::npos) {
            info_line    = _L("Name is invalid;") + _L("illegal characters:") + " " + unusable_symbols;
            m_valid_type = NoValid;
            break;
        }
    }

    if (m_valid_type == Valid && new_dev_name.find(unusable_suffix) != std::string::npos) {
        info_line    = _L("Name is invalid;") + _L("illegal suffix:") + "\n\t" + from_u8(PresetCollection::get_suffix_modified());
        m_valid_type = NoValid;
    }

    if (m_valid_type == Valid && new_dev_name.empty()) {
        info_line    = _L("The name is not allowed to be empty.");
        m_valid_type = NoValid;
    }

    if (m_valid_type == Valid && new_dev_name.find_first_of(' ') == 0) {
        info_line    = _L("The name is not allowed to start with space character.");
        m_valid_type = NoValid;
    }

    if (m_valid_type == Valid && new_dev_name.find_last_of(' ') == new_dev_name.length() - 1) {
        info_line    = _L("The name is not allowed to end with space character.");
        m_valid_type = NoValid;
    }

    // A LAN-mode printer's access code: letters and digits only, as in ConnectPrinterDialog.
    const bool lan      = m_info && m_info->is_lan_mode_printer() && m_codeCtr->IsShown();
    wxString   new_code = lan ? m_codeCtr->GetTextCtrl()->GetValue().Strip(wxString::both) : wxString();
    if (m_valid_type == Valid && lan) {
        if (new_code.empty()) {
            info_line    = _L("The access code is not allowed to be empty.");
            m_valid_type = NoValid;
        }
        for (wxUniChar c : new_code) {
            if (!(('0' <= c && c <= '9') || ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z'))) {
                info_line    = _L("The access code may only contain letters and digits.");
                m_valid_type = NoValid;
                break;
            }
        }
    }

    if (m_valid_type == NoValid) {
        m_static_valid->SetLabel(info_line);
        Layout();
        Fit();
    }

    if (m_valid_type == Valid && lan) {
        m_static_valid->SetLabel(wxEmptyString);
        DeviceManager *dev  = Slic3r::GUI::wxGetApp().getDeviceManager();
        auto           utf8 = new_dev_name.ToUTF8();
        const std::string name(utf8.data(), utf8.length());
        const std::string code    = new_code.ToStdString();
        const std::string dev_id  = m_info->dev_id;
        const bool        changed = code != m_info->get_access_code();
        // The name is the slicer's own for a LAN printer: kept on the object and in the saved
        // local printer entry (no account to rename it through).
        if (name != m_info->dev_name) {
            m_info->dev_name = name;
            if (dev)
                if (MachineObject *local = dev->get_local_machine(dev_id); local && local != m_info)
                    local->dev_name = name;
            DeviceManager::update_local_machine(*m_info);
            BOOST_LOG_TRIVIAL(info) << "edit printer: dev_id=" << dev_id << " LAN printer renamed";
        }
        // The same persistence as the first connect (ConnectPrinterDialog::on_button_confirm):
        // app_config user_access_code and the saved local printer entry.
        // A code the printer has been refusing is redialled on OK even when it was saved unchanged
        // (the printer's code may have been set back): the user asked for another try.
        if (changed) {
            m_info->set_user_access_code(code);
            BOOST_LOG_TRIVIAL(warning) << "edit printer: dev_id=" << dev_id << " access code changed by the user";
        }
        if (dev && (changed || dev->lan_access_code_refused(dev_id)))
            dev->lan_access_code_changed(m_info);
        DPIDialog::EndModal(wxID_OK);
        return;
    }

    if (m_valid_type == Valid) {
        m_static_valid->SetLabel(wxEmptyString);
        DeviceManager *dev      = Slic3r::GUI::wxGetApp().getDeviceManager();
        if (dev) {
            auto           utf8_str = new_dev_name.ToUTF8();
            auto           name     = std::string(utf8_str.data(), utf8_str.length());
            if (m_info)
                dev->modify_device_name(m_info->dev_id, name);
        }
        DPIDialog::EndModal(wxID_CLOSE);
    }
}

PinCodePanel::PinCodePanel(wxWindow* parent, int type, wxWindowID winid /*= wxID_ANY*/, const wxPoint& pos /*= wxDefaultPosition*/, const wxSize& size /*= wxDefaultSize*/)
 {
     wxPanel::Create(parent, winid, pos);
     Bind(wxEVT_PAINT, &PinCodePanel::OnPaint, this);
     SetSize(SELECT_MACHINE_ITEM_SIZE);
     SetMaxSize(SELECT_MACHINE_ITEM_SIZE);
     SetMinSize(SELECT_MACHINE_ITEM_SIZE);

     m_type = type;
     m_bitmap = ScalableBitmap(this, "bind_device_ping_code",10);
     
     this->Bind(wxEVT_ENTER_WINDOW, &PinCodePanel::on_mouse_enter, this);
     this->Bind(wxEVT_LEAVE_WINDOW, &PinCodePanel::on_mouse_leave, this);
     this->Bind(wxEVT_LEFT_UP, &PinCodePanel::on_mouse_left_up, this);
 }

 void PinCodePanel::OnPaint(wxPaintEvent& event)
 {
     wxPaintDC dc(this);
     render(dc);
 }

 void PinCodePanel::render(wxDC& dc)
 {
#ifdef __WXMSW__
     wxSize     size = GetSize();
     wxMemoryDC memdc;
     wxBitmap   bmp(size.x, size.y);
     memdc.SelectObject(bmp);
     memdc.Blit({ 0, 0 }, size, &dc, { 0, 0 });

     {
         wxGCDC dc2(memdc);
         doRender(dc2);
     }

     memdc.SelectObject(wxNullBitmap);
     dc.DrawBitmap(bmp, 0, 0);
#else
     doRender(dc);
#endif
 }

 void PinCodePanel::doRender(wxDC& dc)
 {
     auto size = GetSize();
     dc.DrawBitmap(m_bitmap.bmp(), wxPoint(FromDIP(12), (size.y - m_bitmap.GetBmpSize().y) / 2));
     dc.SetFont(::Label::Head_13);
     dc.SetTextForeground(StateColor::darkModeColorFor(wxColour("#262E30"))); // ORCA fix text not visible on dark theme
     wxString txt;
     if (m_type == 0) {txt = _L("Bind with Pin Code");}
     else if (m_type == 1) {txt = _L("Bind with Access Code");}

     auto txt_size = dc.GetTextExtent(txt);
     dc.DrawText(txt, wxPoint(FromDIP(28), (size.y - txt_size.y) / 2));

     if (m_hover) {
         dc.SetPen(SELECT_MACHINE_BRAND);
         dc.SetBrush(*wxTRANSPARENT_BRUSH);
         dc.DrawRectangle(0, 0, size.x, size.y);
     }
 }

 void PinCodePanel::on_mouse_enter(wxMouseEvent& evt)
 {
     m_hover = true;
     Refresh();
 }

 void PinCodePanel::on_mouse_leave(wxMouseEvent& evt)
 {
     m_hover = false;
     Refresh();
 }

 void PinCodePanel::on_mouse_left_up(wxMouseEvent& evt)
 {
     if (m_type == 0) {
         wxGetApp().popup_ping_bind_dialog();
     }
     else if (m_type == 1) {
         InputIpAddressDialog dlgo;
         dlgo.ShowModal();
     }
 }

 }} // namespace Slic3r::GUI
