#include "PrintHostDialogs.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "libslic3r/UploadName.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>

#include "sentry_wrapper/SentryWrapper.hpp"
#include <wx/frame.h>
#include <wx/progdlg.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/checkbox.h>
#include <wx/button.h>
#include <wx/dataview.h>
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/wrapsizer.h>
#include <wx/wupdlock.h>
#include <wx/debug.h>
#include <wx/msgdlg.h>

#include <boost/log/trivial.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/algorithm/string.hpp>
#include <nlohmann/json.hpp>

#include "GUI.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "GUI_App.hpp"
#include "MsgDialog.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "libslic3r/AppConfig.hpp"
#include "NotificationManager.hpp"
#include "ExtraRenderers.hpp"
#include "format.hpp"
#include "Widgets/StateColor.hpp"
#include "WebPreprintDialog.hpp"
#include "../Utils/PrintHostDevices.hpp"
#include "../Utils/CrealityPrintModel.hpp"
#include "../Utils/PrintHostDeviceStatus.hpp"
#include "../Utils/ElegooCc2.hpp"
#include <wx/choice.h>
#include <wx/combobox.h>
#include <wx/panel.h>

namespace fs = boost::filesystem;
using json = nlohmann::json;

namespace Slic3r {
namespace GUI {

// ------------------------------------------------- the device row + mapping ----

// "#RRGGBB" / "#RRGGBBAA" / "RRGGBB" -> a colour; anything unreadable -> grey.
static wxColour swatch_colour(const std::string& raw)
{
    std::string s = raw;
    if (!s.empty() && s[0] == '#')
        s = s.substr(1);
    if (s.size() >= 6) {
        wxString hex = from_u8("#" + s.substr(0, 6));
        wxColour c;
        if (c.Set(hex))
            return c;
    }
    return wxColour(160, 160, 160);
}

// The closest-colour auto-match lives in PrintHostDevices::auto_match_slot, where the tests reach it.

namespace {

wxColour contrasting_text_color(const wxColour& background)
{
    return background.GetLuminance() < 0.60 ? *wxWHITE : wxColour("#303030");
}

long long color_distance_sq(const wxColour& lhs, const wxColour& rhs)
{
    const long long dr = static_cast<long long>(lhs.Red()) - static_cast<long long>(rhs.Red());
    const long long dg = static_cast<long long>(lhs.Green()) - static_cast<long long>(rhs.Green());
    const long long db = static_cast<long long>(lhs.Blue()) - static_cast<long long>(rhs.Blue());
    return dr * dr + dg * dg + db * db;
}

class FlashforgeSlotCard : public wxPanel
{
public:
    FlashforgeSlotCard(wxWindow* parent)
        : wxPanel(parent, wxID_ANY)
    {
        SetDoubleBuffered(true);
        SetMinSize(wxSize(FromDIP(68), FromDIP(92)));
        SetMaxSize(GetMinSize());
        Bind(wxEVT_PAINT, &FlashforgeSlotCard::on_paint, this);
        Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent& e) {
            m_hover = true;
            SetCursor(wxCursor(m_enabled ? wxCURSOR_HAND : wxCURSOR_NO_ENTRY));
            Refresh();
            e.Skip();
        });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& e) {
            m_hover = false;
            SetCursor(wxCursor(wxCURSOR_ARROW));
            Refresh();
            e.Skip();
        });
        Bind(wxEVT_LEFT_DOWN, &FlashforgeSlotCard::on_left_down, this);
    }

    void set_slot(const Slic3r::FlashforgeMaterialSlot& slot, bool enabled)
    {
        m_slot_id  = slot.slot_id;
        m_color    = parse_color(slot.material_color);
        m_name     = slot.material_name.empty() ? _L("Unknown") : from_u8(slot.material_name);
        m_empty    = !slot.has_filament;
        m_enabled  = enabled && !m_empty;
        Refresh();
    }

private:
    static wxColour parse_color(const std::string& raw)
    {
        wxColour color(from_u8(raw));
        if (color.IsOk())
            return color;

        std::string value = raw;
        boost::trim(value);
        if (!value.empty() && value.front() != '#')
            value.insert(value.begin(), '#');
        color = wxColour(from_u8(value));
        return color.IsOk() ? color : wxColour("#D0D0D0");
    }

    void on_left_down(wxMouseEvent& e)
    {
        if (!m_enabled)
            return;

        wxCommandEvent evt(wxEVT_BUTTON, GetId());
        evt.SetInt(m_slot_id);
        evt.SetString(m_color.GetAsString(wxC2S_HTML_SYNTAX));
        wxPostEvent(this, evt);
        e.Skip();
    }

    void on_paint(wxPaintEvent&)
    {
        wxPaintDC dc(this);
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc == nullptr)
            return;

        const wxSize size           = GetSize();
        const int    circle_size    = FromDIP(24);
        const int    outline_width  = (m_hover && m_enabled) ? FromDIP(2) : FromDIP(1);
        const wxRect body_rect(FromDIP(7), FromDIP(26), size.x - FromDIP(14), size.y - FromDIP(32));
        const wxColour badge_color  = m_enabled ? wxSystemSettings::GetColour(wxSYS_COLOUR_HIGHLIGHT)
                                                : wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT);
        const wxColour body_border  = m_enabled ? wxSystemSettings::GetColour(wxSYS_COLOUR_BTNSHADOW)
                                                : wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT);

        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush((m_hover && m_enabled) ? badge_color.ChangeLightness(130) : badge_color));
        gc->DrawEllipse((size.x - circle_size) / 2.0, 0, circle_size, circle_size);

        dc.SetFont(::Label::Body_13);
        dc.SetTextForeground(*wxWHITE);
        const wxString slot_txt  = wxString::Format("%d", m_slot_id);
        const wxSize   slot_size = dc.GetTextExtent(slot_txt);
        dc.DrawText(slot_txt, (size.x - slot_size.x) / 2, (circle_size - slot_size.y) / 2);

        const wxColour bg_color = m_empty ? wxColour("#F6F6F6") : m_color;
        gc->SetPen(wxPen(body_border, outline_width));
        gc->SetBrush(wxBrush(bg_color));
        gc->DrawRoundedRectangle(body_rect.x, body_rect.y, body_rect.width, body_rect.height, FromDIP(8));

        dc.SetFont(::Label::Body_12);
        dc.SetTextForeground(contrasting_text_color(bg_color));

        wxString label = m_empty ? _L("Empty") : m_name;
        if (dc.GetTextExtent(label).x > body_rect.width - FromDIP(8))
            dc.SetFont(::Label::Body_10);
        if (dc.GetTextExtent(label).x > body_rect.width - FromDIP(8)) {
            while (!label.empty() && dc.GetTextExtent(label + "...").x > body_rect.width - FromDIP(8))
                label.RemoveLast();
            label += "...";
        }
        const wxSize label_size = dc.GetTextExtent(label);
        dc.DrawText(label, body_rect.x + (body_rect.width - label_size.x) / 2, body_rect.y + (body_rect.height - label_size.y) / 2);
    }

private:
    int      m_slot_id {0};
    wxColour m_color {*wxWHITE};
    wxString m_name;
    bool     m_empty {true};
    bool     m_enabled {false};
    bool     m_hover {false};
};

class FlashforgeSlotDialog : public DPIDialog
{
public:
    FlashforgeSlotDialog(wxWindow* parent, const wxString& material_name)
        : DPIDialog(parent, wxID_ANY, _L("Choose a slot for the selected color"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
        , m_material_name(material_name)
    {
        SetFont(wxGetApp().normal_font());
        SetBackgroundColour(*wxWHITE);

        auto* root = new wxBoxSizer(wxVERTICAL);
        auto* title = new wxStaticText(this, wxID_ANY, _L("Material in the material station"));
        title->SetFont(::Label::Head_13);
        root->Add(title, 0, wxALL | wxALIGN_CENTER_HORIZONTAL, FromDIP(12));

        m_grid = new wxGridSizer(1, 4, FromDIP(10), FromDIP(12));
        auto* grid_row = new wxBoxSizer(wxHORIZONTAL);
        grid_row->AddStretchSpacer();
        grid_row->Add(m_grid, 0);
        grid_row->AddStretchSpacer();
        root->Add(grid_row, 0, wxLEFT | wxRIGHT | wxEXPAND, FromDIP(18));

        auto* tip = new wxStaticText(this, wxID_ANY, _L("Only materials of the same type can be selected."));
        tip->SetForegroundColour(wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
        root->Add(tip, 0, wxALL | wxALIGN_CENTER_HORIZONTAL, FromDIP(12));

        SetSizer(root);
        SetMinSize(wxSize(FromDIP(460), FromDIP(240)));

        for (int i = 0; i < 4; ++i) {
            auto* card = new FlashforgeSlotCard(this);
            card->Bind(wxEVT_BUTTON, [this](wxCommandEvent& e) {
                m_selected_slot_id = e.GetInt();
                m_selected_color   = wxColour(e.GetString());
                EndModal(wxID_OK);
            });
            m_cards.push_back(card);
            m_grid->Add(card, 0);
        }

        wxGetApp().UpdateDlgDarkUI(this);
        Layout();
        Fit();
        CenterOnParent();
        Refresh();
    }

    void update_slots(const std::vector<Slic3r::FlashforgeMaterialSlot>& slots, const std::function<bool(const Slic3r::FlashforgeMaterialSlot&)>& matcher)
    {
        for (size_t i = 0; i < m_cards.size(); ++i) {
            Slic3r::FlashforgeMaterialSlot slot;
            slot.slot_id = static_cast<int>(i) + 1;
            if (const auto it = std::find_if(slots.begin(), slots.end(), [&](const Slic3r::FlashforgeMaterialSlot& item) { return item.slot_id == slot.slot_id; }); it != slots.end())
                slot = *it;
            const bool enabled = slot.has_filament && matcher(slot);
            m_cards[i]->set_slot(slot, enabled);
        }
        Layout();
        Fit();
    }

    bool has_selection() const { return m_selected_slot_id > 0; }
    int selected_slot_id() const { return m_selected_slot_id; }
    wxColour selected_color() const { return m_selected_color; }

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override
    {
        Fit();
        Refresh();
        if (suggested_rect.IsEmpty())
            return;
        SetSize(suggested_rect.GetSize());
    }

private:
    wxString                         m_material_name;
    wxGridSizer*                     m_grid {nullptr};
    std::vector<FlashforgeSlotCard*> m_cards;
    int                              m_selected_slot_id {0};
    wxColour                         m_selected_color;
};

class FlashforgeMaterialMapWidget : public wxPanel
{
public:
    using SelectFn = std::function<void(FlashforgeMaterialMapWidget*)>;

    FlashforgeMaterialMapWidget(wxWindow* parent, int tool_id, const wxColour& color, const wxString& material_name, SelectFn on_select)
        : wxPanel(parent, wxID_ANY)
        , m_tool_id(tool_id)
        , m_color(color)
        , m_name(material_name.Strip())
        , m_select_fn(std::move(on_select))
    {
        SetDoubleBuffered(true);
        const wxSize size(FromDIP(72), FromDIP(58));
        SetSize(size);
        SetMinSize(size);
        SetMaxSize(size);
        Bind(wxEVT_PAINT, &FlashforgeMaterialMapWidget::on_paint, this);
        Bind(wxEVT_LEFT_DOWN, &FlashforgeMaterialMapWidget::on_left_down, this);

    }

    int tool_id() const { return m_tool_id; }
    int selected_slot_id() const { return m_slot_id; }
    bool is_slot_selected() const { return m_slot_id > 0; }
    wxString material_name() const { return m_name; }

    void set_enable_mapping(bool enable)
    {
        if (m_mapping_enabled == enable)
            return;
        m_mapping_enabled = enable;
        if (!enable)
            reset_slot();
        Enable(enable);
        Refresh();
    }

    void set_slot_selection(int slot_id, const wxColour& slot_color)
    {
        m_slot_id = slot_id;
        m_slot_color = slot_color;
        Refresh();
    }

    void reset_slot()
    {
        m_slot_id = 0;
        m_slot_color = wxColour("#DDDDDD");
        Refresh();
    }

    void update_popup_slots(const std::vector<Slic3r::FlashforgeMaterialSlot>& slots, const std::function<bool(const Slic3r::FlashforgeMaterialSlot&)>& matcher)
    {
        m_slots_snapshot = slots;
        m_matcher        = matcher;
    }

    wxSize DoGetBestSize() const override
    {
        return wxSize(FromDIP(72), FromDIP(58));
    }

private:
    void on_left_down(wxMouseEvent& e)
    {
        if (!m_mapping_enabled)
            return;

        FlashforgeSlotDialog dlg(this, m_name);
        dlg.update_slots(m_slots_snapshot, m_matcher);
        m_selected = true;
        Refresh();
        if (dlg.ShowModal() == wxID_OK && dlg.has_selection()) {
            m_slot_id    = dlg.selected_slot_id();
            m_slot_color = dlg.selected_color();
            if (m_select_fn)
                m_select_fn(this);
        }
        m_selected = false;
        Refresh();
        e.Skip();
    }

    void on_paint(wxPaintEvent&)
    {
        wxPaintDC dc(this);
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc == nullptr)
            return;

        const wxSize size = GetSize();
        const int half_h = size.y / 2;
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(m_color));
        gc->DrawRoundedRectangle(0, 0, size.x, half_h, FromDIP(3));
        gc->DrawRectangle(0, half_h - FromDIP(3), size.x, FromDIP(3));

        gc->SetBrush(wxBrush(m_mapping_enabled ? m_slot_color : wxColour("#DDDDDD")));
        gc->DrawRoundedRectangle(0, half_h, size.x, half_h, FromDIP(3));
        gc->DrawRectangle(0, half_h, size.x, FromDIP(3));

        if (m_selected) {
            gc->SetPen(wxPen(wxColour("#00AE42"), FromDIP(2)));
            gc->SetBrush(*wxTRANSPARENT_BRUSH);
            gc->DrawRoundedRectangle(0, 0, size.x - FromDIP(1), size.y - FromDIP(1), FromDIP(3));
        } else if (m_color.GetLuminance() > 0.95 || m_slot_color.GetLuminance() > 0.95) {
            gc->SetPen(wxPen(wxColour("#ACACAC"), FromDIP(1)));
            gc->SetBrush(*wxTRANSPARENT_BRUSH);
            gc->DrawRoundedRectangle(0, 0, size.x - FromDIP(1), size.y - FromDIP(1), FromDIP(3));
        }

        dc.SetFont(::Label::Body_13);
        dc.SetTextForeground(contrasting_text_color(m_color));
        wxString top_text = m_name;
        if (dc.GetTextExtent(top_text).x > size.x - FromDIP(10)) {
            dc.SetFont(::Label::Body_10);
        }
        wxSize top_size = dc.GetTextExtent(top_text);
        dc.DrawText(top_text, (size.x - top_size.x) / 2, (half_h - top_size.y) / 2);

        dc.SetFont(::Label::Body_13);
        dc.SetTextForeground(contrasting_text_color(m_slot_color));
        const wxString bottom_text = m_slot_id > 0 ? wxString::Format("%d", m_slot_id) : "-";
        const wxSize bottom_size = dc.GetTextExtent(bottom_text);
        dc.DrawText(bottom_text, (size.x - bottom_size.x - FromDIP(10)) / 2, half_h + (half_h - bottom_size.y) / 2);

        wxPoint pts[3] = {
            wxPoint(size.x - FromDIP(18), half_h + half_h / 2 - FromDIP(2)),
            wxPoint(size.x - FromDIP(10), half_h + half_h / 2 - FromDIP(2)),
            wxPoint(size.x - FromDIP(14), half_h + half_h / 2 + FromDIP(3))
        };
        dc.SetBrush(wxBrush(contrasting_text_color(m_slot_color)));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.DrawPolygon(3, pts);
    }

private:
    int                  m_tool_id {-1};
    wxColour             m_color;
    wxString             m_name;
    wxColour             m_slot_color {wxColour("#DDDDDD")};
    int                  m_slot_id {0};
    bool                 m_selected {false};
    bool                 m_mapping_enabled {true};
    SelectFn             m_select_fn;
    std::vector<Slic3r::FlashforgeMaterialSlot> m_slots_snapshot;
    std::function<bool(const Slic3r::FlashforgeMaterialSlot&)> m_matcher;
};

static FlashforgeMaterialMapWidget* as_ff_map_widget(wxWindow* window)
{
    return dynamic_cast<FlashforgeMaterialMapWidget*>(window);
}

} // namespace

// The tile label ("1B", "T2") of the slot whose Slot::index is `protocol_index`, so a warning names
// the tray the way the swatches do. Positional (third_party_slots_from), never the raw tray id.
static wxString third_party_slot_tile_label(const PrintHostDevices::Status& st, int protocol_index)
{
    for (const ThirdPartyDeviceSlot& ds : third_party_slots_from(st.slots, st.mmu_grouped()))
        if (ds.index == protocol_index)
            return from_u8(slot_display_label(ds));
    return wxString::Format("%d", protocol_index + 1);
}

// 1-based wxChoice selection, 0 = "As sliced". CFS keeps type+colour over external; a QIDI Box
// never matches on colour alone; everyone else is closest loaded colour.
static int mapping_auto_match_choice(const PrintHostDevices::Status& st, const SendPlateFilament& f)
{
    if (st.cfs) {
        const int idx = st.k3 ? PrintHostDevices::k3_auto_match(f.type, f.colour, f.sliced_nozzle, st.slots) :
                                PrintHostDevices::cfs_auto_match(f.type, f.colour, st.slots, true);
        return idx >= 0 ? idx + 1 : 0;
    }
    return PrintHostDevices::auto_match_slot(st.slots, f.colour, f.type, st.qidi_box);
}

static void append_unique_mapping_lines(wxString& out, const wxString& block)
{
    size_t start = 0;
    while (start <= block.size()) {
        const size_t     nl   = block.find('\n', start);
        const wxString   line = (nl == wxString::npos) ? block.Mid(start) : block.Mid(start, nl - start);
        if (!line.IsEmpty()) {
            bool seen = false;
            size_t ostart = 0;
            while (!seen && ostart <= out.size()) {
                const size_t onl = out.find('\n', ostart);
                const wxString existing = (onl == wxString::npos) ? out.Mid(ostart) : out.Mid(ostart, onl - ostart);
                if (existing == line)
                    seen = true;
                if (onl == wxString::npos)
                    break;
                ostart = onl + 1;
            }
            if (!seen) {
                if (!out.IsEmpty())
                    out += "\n";
                out += line;
            }
        }
        if (nl == wxString::npos)
            break;
        start = nl + 1;
    }
}

static const char *CONFIG_KEY_PATH  = "printhost_path";
static const char *CONFIG_KEY_GROUP = "printhost_group";
static const char* CONFIG_KEY_STORAGE = "printhost_storage";
static const char* CONFIG_KEY_CREALITY_CFS       = "creality_send_use_cfs";
static const char* CONFIG_KEY_CREALITY_CALIBRATE = "creality_send_calibrate";
// The QIDI print options, remembered between sends like QIDIStudio's own switches. The Box switch
// is not: it starts on whenever a Box slot is loaded, so a mapping is never skipped by accident
// (PrintHostDevices::qidi_option_defaults).
static const char* CONFIG_KEY_QIDI_LEVELING  = "qidi_send_bed_leveling";
static const char* CONFIG_KEY_QIDI_TIMELAPSE = "qidi_send_timelapse";
static const char* CONFIG_KEY_QIDI_POLAR     = "qidi_send_polar_cooler";

namespace {
// The stem of the file the dialog was opened for, cleaned, as the name to use when a typed name
// cleans down to nothing.
std::string upload_fallback_stem(const fs::path& path)
{
    const std::string stem = Slic3r::sanitize_upload_filename(path.stem().string(), Slic3r::upload_name_rules::print_host(), "plate_1");
    return stem.empty() ? std::string("plate_1") : stem;
}
} // namespace

PrintHostSendDialog::PrintHostSendDialog(const fs::path &path, PrintHostPostUploadActions post_actions, const wxArrayString &groups, const wxArrayString& storage_paths, const wxArrayString& storage_names, bool switch_to_device_tab)
    : MsgDialog(static_cast<wxWindow*>(wxGetApp().mainframe), _L("Send G-code to printer host"), _L("Upload to Printer Host with the following filename:"), 0) // Set style = 0 to avoid default creation of the "OK" button. 
                                                                                                                                                               // All buttons will be added later in this constructor 
    , txt_filename(new wxTextCtrl(this, wxID_ANY))
    , combo_groups(!groups.IsEmpty() ? new wxComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, groups, wxCB_READONLY) : nullptr)
    , combo_storage(storage_names.GetCount() > 1 ? new wxComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, storage_names, wxCB_READONLY) : nullptr)
    , post_upload_action(PrintHostPostUploadAction::None)
    , m_paths(storage_paths)
    , m_switch_to_device_tab(switch_to_device_tab)
    , m_path(path)
    , m_post_actions(post_actions)
    , m_storage_names(storage_names)
    , m_ori_file_path(path)
{
#ifdef __APPLE__
    txt_filename->OSXDisableAllSmartSubstitutions();
#endif
}
void PrintHostSendDialog::set_devices(const std::string& model_key, const std::vector<PrintHostDevices::Device>& devices, const std::string& preselect_id)
{
    m_model_key    = model_key;
    m_devices      = devices;
    m_preselect_id = preselect_id;
}

void PrintHostSendDialog::set_plate_filaments(std::vector<SendPlateFilament> filaments)
{
    m_plate_filaments = std::move(filaments);
}

std::string PrintHostSendDialog::device_id() const
{
    if (m_device_sel < 0 || m_device_sel >= (int) m_devices.size())
        return {};
    return m_devices[m_device_sel].id;
}

std::string PrintHostSendDialog::filament_mapping() const
{
    if (m_creality_use_cfs && !m_creality_use_cfs->GetValue())
        return {};
    // The QIDI Box switched off: the print runs from the extruder's own spool, nothing is mapped.
    if (m_qidi_use_box && !m_qidi_use_box->GetValue())
        return {};
    if (m_filament_map)
        return m_filament_map->filament_mapping();
    std::string out;
    for (size_t i = 0; i < m_mapping_choices.size() && i < m_mapping_filament.size(); ++i) {
        const int sel = m_mapping_choices[i]->GetSelection();
        if (sel <= 0) // 0 is "As sliced"
            continue;
        const int slot = sel - 1;
        if (slot < 0 || slot >= (int) m_device_status.slots.size())
            continue;
        if (!out.empty())
            out += ",";
        out += std::to_string(m_mapping_filament[i]) + ":" + std::to_string(m_device_status.slots[slot].index);
    }
    return out;
}

std::string PrintHostSendDialog::qidi_start_script() const
{
    if (!m_device_status.qidi && !m_qidi_blind)
        return {};
    PrintHostDevices::QidiPrintOptions o;
    if (m_qidi_use_box)
        o.use_box = m_qidi_use_box->GetValue() ? 1 : 0;
    if (m_qidi_leveling)
        o.bed_leveling = m_qidi_leveling->GetValue() ? 1 : 0;
    if (m_qidi_polar_cooler)
        o.polar_cooler = m_qidi_polar_cooler->GetValue() ? 1 : 0;
    return PrintHostDevices::qidi_start_script(o, filament_mapping());
}

std::string PrintHostSendDialog::qidi_leveling_script() const
{
    if ((!m_device_status.qidi && !m_qidi_blind) || !m_qidi_leveling)
        return {};
    PrintHostDevices::QidiPrintOptions o;
    o.bed_leveling = m_qidi_leveling->GetValue() ? 1 : 0;
    return PrintHostDevices::qidi_leveling_script(o);
}

int PrintHostSendDialog::qidi_timelapse() const
{
    return m_qidi_timelapse ? (m_qidi_timelapse->GetValue() ? 1 : 0) : -1;
}

void PrintHostSendDialog::offer_unload_at_end(bool preset_default)
{
    m_offer_unload   = true;
    m_unload_default = preset_default;
}

bool PrintHostSendDialog::unload_at_end() const
{
    // A plain Upload starts nothing, so there is no end of print to unload at; the flag would sit
    // on the printer waiting for whatever job someone starts next.
    if (!m_check_unload || post_upload_action != PrintHostPostUploadAction::StartPrint)
        return false;
    return m_check_unload->GetValue();
}

// The target first: which printer this plate is going to, before its file name. With one device it
// is still shown - a farm of one is a farm, and the row says which address is about to be used.
void PrintHostSendDialog::build_device_ui()
{
    if (m_devices.empty())
        return;

    wxArrayString names;
    int           sel = 0;
    for (size_t i = 0; i < m_devices.size(); ++i) {
        const PrintHostDevices::Device& d = m_devices[i];
        wxString                        label = from_u8(d.display_name());
        if (!d.alias.empty() && d.alias != d.address)
            label += "  " + from_u8(d.address);
        names.Add(label);
        if (!m_preselect_id.empty() && d.id == m_preselect_id)
            sel = (int) i;
    }
    if (const wxArrayString own = device_labels(); own.size() == names.size())
        names = own;
    m_label_devices = new wxStaticText(this, wxID_ANY, _L("Printer") + ":");
    content_sizer->Add(m_label_devices);
    m_combo_devices = new wxComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, names, wxCB_READONLY);
    m_combo_devices->SetSelection(sel);
    m_device_sel = sel;
    content_sizer->Add(m_combo_devices, 0, wxEXPAND | wxBOTTOM, VERT_SPACING);
    add_below_devices();

    m_device_note = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_device_note->Wrap(note_wrap_width());
    content_sizer->Add(m_device_note, 0, wxBOTTOM, VERT_SPACING);
    add_below_device_note();

    m_mapping_panel = new wxPanel(this, wxID_ANY);
    m_mapping_sizer = new wxBoxSizer(wxVERTICAL);
    m_mapping_panel->SetSizer(m_mapping_sizer);
    content_sizer->Add(m_mapping_panel, 0, wxEXPAND | wxBOTTOM, VERT_SPACING);
    m_mapping_note = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_mapping_note->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#E8A33D")));
    m_mapping_note->Hide();
    content_sizer->Add(m_mapping_note, 0, wxBOTTOM, VERT_SPACING);

    m_creality_panel = new wxPanel(this, wxID_ANY);
    m_creality_sizer = new wxBoxSizer(wxVERTICAL);
    m_creality_panel->SetSizer(m_creality_sizer);
    m_creality_panel->Hide();
    content_sizer->Add(m_creality_panel, 0, wxEXPAND | wxBOTTOM, VERT_SPACING);

    m_qidi_panel = new wxPanel(this, wxID_ANY);
    m_qidi_sizer = new wxBoxSizer(wxVERTICAL);
    m_qidi_panel->SetSizer(m_qidi_sizer);
    content_sizer->Add(m_qidi_panel, 0, wxEXPAND | wxBOTTOM, 2 * VERT_SPACING);

    m_vendor_panel = new wxPanel(this, wxID_ANY);
    m_vendor_sizer = new wxBoxSizer(wxVERTICAL);
    m_vendor_panel->SetSizer(m_vendor_sizer);
    m_vendor_panel->Hide();
    content_sizer->Add(m_vendor_panel, 0, wxEXPAND | wxBOTTOM, VERT_SPACING);

    m_combo_devices->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) {
        m_device_sel = m_combo_devices->GetSelection();
        refresh_device_status();
    });
    refresh_device_status();
}

PrintHostSendDialog::~PrintHostSendDialog()
{
    if (m_probe_token) {
        std::lock_guard<std::mutex> lock(m_probe_token->mtx);
        m_probe_token->alive = false;
    }
    if (m_probe_thread.joinable()) {
        wxBusyCursor busy;
        m_probe_thread.join();
    }
}

void PrintHostSendDialog::apply_device_status()
{
    if (m_device_note) {
        wxString text;
        if (m_device_status.probed && m_device_status.online && !m_device_status.state.empty())
            text = format_wxstr(_L("Status: %1%"), from_u8(m_device_status.state));
        else if (m_device_status.probed && !m_device_status.online)
            text = _L("Status: unknown");
        if (m_device_status.qidi_box_inconsistent) {
            if (!text.IsEmpty())
                text += "  ";
            // The Box answer does not add up: say what, and that only an upload goes out.
            text += _L("The QIDI Box's answer does not add up, so no slot is picked and the print is not started; the "
                       "file can still be uploaded.") +
                    " (" + from_u8(m_device_status.qidi_box_problem) + ")";
        } else if (!m_device_status.slots_have_filaments && !m_device_status.note.empty()) {
            if (!text.IsEmpty())
                text += "  ";
            text += _(from_u8(m_device_status.note));
        } else if (m_device_status.cfs && m_device_status.slots_have_filaments) {
            if (!text.IsEmpty())
                text += "  ";
            const std::string variant = m_device_status.cfs_variant.empty() ? std::string("CFS") : m_device_status.cfs_variant;
            if (m_device_status.k3)
                text += format_wxstr(_L("%1%: each filament is fed from the slot picked below."), from_u8(variant));
            else
                text += format_wxstr(_L("%1%: each filament is fed from the slot picked below. \"As sliced\" leaves the printer on the external spool."),
                                     from_u8(variant));
        } else if (m_device_status.qidi_box && m_device_status.slots_have_filaments) {
            if (!text.IsEmpty())
                text += "  ";
            text += _L("QIDI Box: each filament is fed from the slot picked below. A print is only started "
                       "once every filament has a slot.");
        } else if (m_device_status.k3_holders && !m_device_status.note.empty()) {
            if (!text.IsEmpty())
                text += "  ";
            text += _(from_u8(m_device_status.note));
        } else if ((m_device_status.happy_hare || m_device_status.afc) && m_device_status.slots_have_filaments) {
            if (!text.IsEmpty())
                text += "  ";
            // Read-only on purpose: no gate or lane mapping goes out at print start.
            text += _L("Happy Hare / AFC: the gates or lanes are shown as the printer reports them. The slicer does not "
                       "set which one feeds each filament; the printer's own tool-to-gate map does.");
        }
        if (m_device_status.k3) {
            if (!text.IsEmpty())
                text += "\n";
            text += k3_nozzle_note();
        }
        // A printer that may carry a QIDI Box and did not answer: nobody knows what its Box would
        // feed, so a print is not started without the person saying so.
        // The QIDI options are not offered blind either: they go out as G-code to a printer that has
        // to answer first (PrintHostJobQueue checks it is idle), and one that did not answer the
        // probe would stop the whole send.
        if (PrintHostDevices::qidi_send_policy(qidi_send_facts()) == PrintHostDevices::QidiSendPolicy::UploadOnlyNoProbe) {
            if (!text.IsEmpty())
                text += "\n";
            text += _L("Couldn't read the QIDI Box. The printer would use its last saved slots, which may hold another "
                       "material. Upload is the safe choice; Upload and Print will ask first.");
        }
        if (print_blocked() && PrintHostDevices::busy_printing(m_device_status.state)) {
            if (!text.IsEmpty())
                text += "  ";
            text += _L("This printer is busy with a print, so this plate can be uploaded but not started.");
        }
        m_device_note->SetLabel(text);
        m_device_note->Wrap(note_wrap_width());
        m_device_note->Show(!text.IsEmpty());
    }
    rebuild_mapping_rows();
    rebuild_creality_options();
    rebuild_qidi_options();
    rebuild_vendor_options();
    update_mapping_enabled();
    // Only a Creality probe (on its worker) ever disabled the buttons; every other host never
    // touches them here, exactly as before.
    if (m_probe_pending) {
        m_probe_pending = false;
        set_send_enabled(true);
    }
    update_print_button();
    content_sizer->Layout();
    Layout();
    Fit();
}

void PrintHostSendDialog::set_send_enabled(bool on)
{
    if (Button *b = get_button(wxID_OK))
        b->Enable(on);
    if (Button *b = get_button(wxID_YES))
        b->Enable(on);
}

bool PrintHostSendDialog::print_blocked() const
{
    return m_device_status.qidi && PrintHostDevices::busy_printing(m_device_status.state);
}

// A QIDI printer that is printing or paused is not started from here: the start sends the Box
// mapping and print options ahead of the file, and they must never reach a running print. The queue checks again
// just before it sends anything (PrintHostJobQueue::priv::perform_job). Upload stays available.
void PrintHostSendDialog::update_print_button()
{
    if (m_probe_pending)
        return;
    if (Button* btn = get_button(wxID_YES))
        btn->Enable(!print_blocked());
}

PrintHostDevices::QidiSendFacts PrintHostSendDialog::qidi_send_facts() const
{
    PrintHostDevices::QidiSendFacts f;
    f.model_may_have_box = PrintHostDevices::qidi_box_capable_model(m_printer_model) ||
                           PrintHostDevices::qidi_box_capable_model(m_model_key);
    if (m_device_sel >= 0 && m_device_sel < (int) m_devices.size())
        f.model_may_have_box = f.model_may_have_box || PrintHostDevices::qidi_box_capable_model(m_devices[m_device_sel].printer_model);
    f.probe_ok    = m_device_status.online;
    f.qidi        = m_device_status.qidi;
    f.box_present = m_device_status.qidi_box;
    f.busy        = PrintHostDevices::busy_printing(m_device_status.state);
    f.use_box     = m_qidi_use_box ? m_qidi_use_box->GetValue() : m_device_status.qidi_box;
    f.box_inconsistent = m_device_status.qidi_box_inconsistent;
    for (const SendPlateFilament& p : m_plate_filaments)
        if (p.used)
            ++f.used_filaments;
    // Through mapping_choice_positions(), not the wxChoice rows themselves, so a swatch panel that
    // answers it (the third-party map panel) is read the same way.
    const std::vector<int> positions = mapping_choice_positions();
    for (size_t i = 0; i < positions.size() && i < m_mapping_filament.size(); ++i) {
        const int pos = positions[i];
        if (pos < 0 || pos >= (int) m_device_status.slots.size())
            continue;
        ++f.mapped_filaments;
        if (!m_device_status.slots[pos].loaded)
            ++f.mapped_to_empty;
        const SendPlateFilament* p = plate_filament(m_mapping_filament[i]);
        if (!PrintHostDevices::filament_types_match(p ? p->type : std::string(), m_device_status.slots[pos].type))
            ++f.type_mismatches;
    }
    return f;
}

wxString PrintHostSendDialog::qidi_mapping_problems(bool& unmapped, bool& mismatched) const
{
    unmapped = mismatched = false;
    wxString out;
    auto add = [&out](const wxString& line) {
        if (!out.IsEmpty())
            out += "\n";
        out += line;
    };
    auto filament_name = [](const SendPlateFilament& p) {
        wxString n = format_wxstr(_L("Filament %1%"), p.index + 1);
        if (!p.type.empty())
            n += " (" + from_u8(p.type) + ")";
        return n;
    };
    const std::vector<int> positions = mapping_choice_positions();
    for (const SendPlateFilament& p : m_plate_filaments) {
        if (!p.used)
            continue;
        int pos = -1;
        for (size_t i = 0; i < positions.size() && i < m_mapping_filament.size(); ++i)
            if (m_mapping_filament[i] == p.index)
                pos = positions[i];
        if (pos < 0 || pos >= (int) m_device_status.slots.size()) {
            unmapped = true;
            add(format_wxstr(_L("%1%: no QIDI Box slot picked."), filament_name(p)));
            continue;
        }
        const PrintHostDevices::Slot& s = m_device_status.slots[pos];
        if (!s.loaded) {
            mismatched = true;
            add(format_wxstr(_L("%1% goes to %2%, which the printer reports as empty."), filament_name(p), from_u8(s.label())));
            continue;
        }
        if (!PrintHostDevices::filament_types_match(p.type, s.type)) {
            mismatched = true;
            add(format_wxstr(_L("%1% goes to %2%, which holds %3%."), filament_name(p), from_u8(s.label()),
                             s.type.empty() ? _L("an unknown material") : from_u8(s.type)));
        }
    }
    return out;
}

wxString PrintHostSendDialog::slot_type_mismatches() const
{
    wxString               out;
    const std::vector<int> positions = mapping_choice_positions();
    for (size_t i = 0; i < positions.size() && i < m_mapping_filament.size(); ++i) {
        const int pos = positions[i];
        if (pos < 0 || pos >= (int) m_device_status.slots.size())
            continue;
        const SendPlateFilament*      p = plate_filament(m_mapping_filament[i]);
        const PrintHostDevices::Slot& s = m_device_status.slots[pos];
        // Only where both sides name a material: an unnamed slot is not evidence of a mismatch here.
        if (p == nullptr || p->type.empty() || s.type.empty() || PrintHostDevices::filament_types_match(p->type, s.type))
            continue;
        if (!out.IsEmpty())
            out += "\n";
        out += format_wxstr(_L("Filament %1% (%2%) goes to %3%, which holds %4%."), p->index + 1, from_u8(p->type),
                            from_u8(s.label()), from_u8(s.type));
    }
    return out;
}

namespace {
// A question whose affirmative answer (Yes, which a phone request auto-answers) is the safe one,
// and whose risky answer is a button of its own that nothing auto-answers.
class QidiStartQuestion : public MessageDialog
{
public:
    QidiStartQuestion(wxWindow* parent, const wxString& message, const wxString& safe_label, const wxString& risky_label, bool retry,
                      const wxString& caption = wxString())
        : MessageDialog(parent, message, caption.IsEmpty() ? _L("QIDI Box") : caption, wxYES | (retry ? wxCANCEL : 0) | wxICON_WARNING)
    {
        SetButtonLabel(wxID_YES, safe_label, true);
        if (retry)
            SetButtonLabel(wxID_CANCEL, _L("Retry"));
        add_button(wxID_IGNORE, false, risky_label);
        finalize();
    }
};
} // namespace

// The QIDI Box firmware feeds T<n> from its saved value_t<n>, and only the sending slicer sets it:
// a print started without a complete, checked mapping runs on whatever the previous print left
// there - a PLA plate fed the ASA from another slot, at PLA settings. PrintHostDevices::
// qidi_send_policy decides; this only asks the person where it says to.
bool PrintHostSendDialog::confirm_qidi_start()
{
    if (m_device_status.k3 && !confirm_k3_start())
        return false;
    using PrintHostDevices::QidiSendPolicy;
    const QidiSendPolicy policy = PrintHostDevices::qidi_send_policy(qidi_send_facts());
    // What this send saw in the Box, slot by slot, for the log a report comes with.
    if (m_device_status.qidi)
        BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: " << PrintHostDevices::describe_qidi_box(m_device_status) << " (policy "
                                   << (int) policy << ", mapping '" << filament_mapping() << "')";
    switch (policy) {
    case QidiSendPolicy::NotApplicable: {
        // Any other printer that names what is in its slots (a CANVAS, a U1's toolheads): a
        // filament sent to a slot of another material is asked about, never sent silently.
        const wxString lines = slot_type_mismatches();
        if (lines.IsEmpty())
            return true;
        const wxString msg = _L("The material in a picked slot does not match the filament it was sliced for. The printer "
                                "heats and prints with the plate's settings whatever is fed:") +
                             "\n\n" + lines + "\n\n" + _L("Print with these slots anyway?");
        QidiStartQuestion q(this, msg, _L("Change the slots"), _L("Print anyway"), false, _L("Material mismatch"));
        const bool        anyway = q.ShowModal() == wxID_IGNORE;
        BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: slot material mismatch, " << (anyway ? "printed anyway" : "not started");
        return anyway;
    }
    case QidiSendPolicy::Start:
    case QidiSendPolicy::StartAsSliced: return true; // never from qidi_send_policy
    case QidiSendPolicy::UploadOnlyBusy: {
        MessageDialog(this, _L("This printer is busy with a print, so this plate can be uploaded but not started."), _L("QIDI Box"),
                      wxOK | wxICON_WARNING)
            .ShowModal();
        return false;
    }
    case QidiSendPolicy::NeedsMapping: {
        bool           unmapped = false, mismatched = false;
        const wxString lines    = qidi_mapping_problems(unmapped, mismatched);
        wxString       msg      = _L("The print was not started: the QIDI Box would feed these filaments from whatever slot the "
                                     "printer used last time, which may hold another material.");
        if (!lines.IsEmpty())
            msg += "\n\n" + lines;
        msg += "\n\n" + _L("Pick a slot for every filament, untick \"Use QIDI Box\" to print from the extruder's own spool, "
                          "or press Upload to send the file without starting it.");
        MessageDialog(this, msg, _L("QIDI Box"), wxOK | wxICON_WARNING).ShowModal();
        BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: QIDI Box print not started, a used filament has no slot";
        return false;
    }
    case QidiSendPolicy::ConfirmTypeMismatch: {
        bool           unmapped = false, mismatched = false;
        const wxString lines    = qidi_mapping_problems(unmapped, mismatched);
        const wxString msg      = _L("The material in a QIDI Box slot does not match the filament it was sliced for. The printer "
                                     "heats and prints with the plate's settings whatever is fed:") +
                             "\n\n" + lines + "\n\n" + _L("Print with these slots anyway?");
        QidiStartQuestion q(this, msg, _L("Change the slots"), _L("Print anyway"), false);
        const bool        anyway = q.ShowModal() == wxID_IGNORE;
        BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: QIDI Box material mismatch, " << (anyway ? "printed anyway" : "not started");
        return anyway;
    }
    case QidiSendPolicy::MappedToEmpty: {
        bool           unmapped = false, mismatched = false;
        const wxString lines    = qidi_mapping_problems(unmapped, mismatched);
        wxString       msg      = _L("The print was not started: a filament would be fed from a QIDI Box slot the printer reports "
                                     "as empty.");
        if (!lines.IsEmpty())
            msg += "\n\n" + lines;
        msg += "\n\n" + _L("Pick a loaded slot for every filament, or press Upload to send the file without starting it.");
        MessageDialog(this, msg, _L("QIDI Box"), wxOK | wxICON_WARNING).ShowModal();
        BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: QIDI Box print not started, a filament is mapped to an empty slot";
        return false;
    }
    case QidiSendPolicy::UploadOnlyInconsistent: {
        const wxString msg = _L("The QIDI Box's answer does not add up, so no slot can be trusted and the print is not "
                                "started:") +
                             "\n\n" + from_u8(m_device_status.qidi_box_problem) + "\n\n" +
                             _L("Upload the file only, and check the Box on the printer's screen before starting it there.");
        QidiStartQuestion q(this, msg, _L("Upload only"), _L("Cancel"), false);
        if (q.ShowModal() == wxID_YES) {
            post_upload_action = PrintHostPostUploadAction::None;
            BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: QIDI Box answer inconsistent, uploaded only";
            return true;
        }
        BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: QIDI Box answer inconsistent, not sent";
        return false;
    }
    case QidiSendPolicy::UploadOnlyNoProbe: {
        const wxString msg = _L("Couldn't read the QIDI Box. Without it this slicer cannot tell the printer which slot feeds "
                                "each filament, and the printer would use whatever slots it was told for its last print - "
                                "possibly another material.") +
                             "\n\n" + _L("Upload the file only, retry reading the printer, or print anyway on the printer's "
                                         "current slot assignment.");
        QidiStartQuestion q(this, msg, _L("Upload only"), _L("Print anyway"), true);
        const int answer = q.ShowModal();
        if (answer == wxID_YES) {
            post_upload_action = PrintHostPostUploadAction::None;
            BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: QIDI Box unreadable, uploaded only";
            return true;
        }
        if (answer == wxID_IGNORE) {
            BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: QIDI Box unreadable, the person chose to print anyway";
            return true;
        }
        // Retry: ask the printer again and leave the dialog open with what it says now.
        if (m_device_sel >= 0 && m_device_sel < (int) m_devices.size())
            refresh_device_status();
        return false;
    }
    }
    return false;
}

std::vector<PrintHostDevices::K3SendProblem> PrintHostSendDialog::k3_problems() const
{
    if (!m_device_status.k3)
        return {};
    const std::vector<int>                        positions = mapping_choice_positions();
    std::vector<PrintHostDevices::K3SendFilament> filaments;
    for (const SendPlateFilament& p : m_plate_filaments) {
        if (!p.used)
            continue;
        PrintHostDevices::K3SendFilament f;
        f.index         = p.index;
        f.sliced_nozzle = p.sliced_nozzle;
        for (size_t i = 0; i < positions.size() && i < m_mapping_filament.size(); ++i)
            if (m_mapping_filament[i] == p.index)
                f.slot = positions[i];
        filaments.push_back(f);
    }
    return PrintHostDevices::k3_send_problems(m_device_status, filaments);
}

wxString PrintHostSendDialog::k3_problem_lines(const std::vector<PrintHostDevices::K3SendProblem>& problems) const
{
    using Kind = PrintHostDevices::K3SendProblem::Kind;
    wxString out;
    for (const PrintHostDevices::K3SendProblem& p : problems) {
        const wxString sliced = from_u8(format_diameter_to_str(p.sliced_nozzle));
        const wxString nozzle = from_u8(format_diameter_to_str(p.nozzle));
        wxString       line;
        switch (p.kind) {
        case Kind::NoSlot: line = format_wxstr(_L("Filament %1% has no CFS slot."), p.filament + 1); break;
        case Kind::SlotNozzle:
            line = format_wxstr(_L("Filament %1% was sliced for a %2% mm nozzle, but its CFS slot feeds a %3% mm nozzle."), p.filament + 1,
                                sliced, nozzle);
            break;
        case Kind::NoSuchNozzle:
            line = format_wxstr(_L("Filament %1% was sliced for a %2% mm nozzle, and the printer reports no nozzle of that size."),
                                p.filament + 1, sliced);
            break;
        case Kind::ToolNozzle:
            line = format_wxstr(_L("Filament %1% was sliced for a %2% mm nozzle, but the printer reports a %3% mm nozzle at position %4%."),
                                p.filament + 1, sliced, nozzle, p.filament + 1);
            break;
        case Kind::EmptySlot: line = format_wxstr(_L("The printer reports the CFS slot of filament %1% as empty."), p.filament + 1); break;
        case Kind::NoLoadedSlots: line = _L("The printer reports no loaded CFS slot."); break;
        }
        if (!out.IsEmpty())
            out += "\n";
        out += line;
    }
    return out;
}

wxString PrintHostSendDialog::k3_nozzle_note() const
{
    wxString nozzles;
    for (size_t i = 0; i < m_device_status.k3_nozzles.size(); ++i) {
        const PrintHostDevices::K3NozzleInfo& n = m_device_status.k3_nozzles[i];
        wxString                              what;
        auto                                  add = [&what](const wxString& part) {
            if (!what.IsEmpty())
                what += ", ";
            what += part;
        };
        if (n.diameter > 0.)
            add(format_wxstr(_L("%1% mm"), from_u8(format_diameter_to_str(n.diameter))));
        else if (n.diameter == 0.)
            add(_L("none fitted"));
        if (!n.type.empty())
            add(from_u8(n.type));
        if (what.IsEmpty())
            continue;
        if (!nozzles.IsEmpty())
            nozzles += "; ";
        nozzles += format_wxstr(_L("Nozzle %1%: %2%"), i + 1, what);
    }
    if (!PrintHostDevices::k3_nozzle_sizes_known(m_device_status)) {
        if (!nozzles.IsEmpty())
            nozzles += "\n";
        nozzles += _L("The printer did not report its nozzle sizes, so they are not checked against the sliced ones.");
    }
    return nozzles;
}

// CrealityPrint does not start a K3 whose nozzles or CFS slots do not fit the plate. The same here, but
// only for what the printer positively reported (k3_send_problems): an answer that could not be read
// never keeps a print from starting.
bool PrintHostSendDialog::confirm_k3_start()
{
    const std::vector<PrintHostDevices::K3SendProblem> problems = k3_problems();
    if (problems.empty())
        return true;
    std::vector<PrintHostDevices::K3SendProblem> blocking;
    for (const PrintHostDevices::K3SendProblem& p : problems)
        if (p.blocks)
            blocking.push_back(p);
    if (!blocking.empty()) {
        MessageDialog(this,
                      _L("The print was not started:") + "\n\n" + k3_problem_lines(blocking) + "\n\n" +
                          _L("Correct this and try again, or press Upload to send the file without starting it."),
                      _L("Creality K3"), wxOK | wxICON_WARNING)
            .ShowModal();
        BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: K3 print not started, " << blocking.size() << " blocking problem(s), first kind "
                                   << (int) blocking.front().kind;
        return false;
    }
    QidiStartQuestion q(this, k3_problem_lines(problems) + "\n\n" + _L("Start the print anyway?"), _L("Go back"), _L("Print anyway"), false,
                        _L("Creality K3"));
    const bool        anyway = q.ShowModal() == wxID_IGNORE;
    BOOST_LOG_TRIVIAL(warning) << "PrintHostSendDialog: K3 start questioned (" << problems.size() << " problem(s), first kind "
                               << (int) problems.front().kind << "), " << (anyway ? "printed anyway" : "not started");
    return anyway;
}

// Every host but CrealityPrint: blocking with a busy cursor, exactly as the devices dialog's Test
// does - a modal send dialog can afford one short request. This is main's behaviour, unchanged, for
// U1 / Moonraker / QIDI / Elegoo / PrusaLink / Flashforge and every host that is not probed.
//
// CrealityPrint only: /info and then a port-9999 boxsInfo WebSocket, each with a 1 s deadline (a K3
// is asked for its nozzles there too, 3 s for all of it), on a joinable worker owned by the dialog. Upload / Upload and Print stay disabled while "Checking
// printer..." is up so an early press cannot send an empty filament_mapping(). The worker never
// touches `this`: its result is posted to the UI thread and dropped there when the dialog closed
// (token->alive) or the person picked another device meanwhile (token->gen).
void PrintHostSendDialog::refresh_device_status()
{
    m_device_status = PrintHostDevices::Status();
    // A Creality probe still out for the previous pick: drop its result, then wait for it (bounded
    // by its deadlines, 2 s or a K3's 4 s) so only one worker is ever alive.
    if (m_probe_token) {
        std::lock_guard<std::mutex> lock(m_probe_token->mtx);
        ++m_probe_token->gen;
    }
    if (m_probe_thread.joinable()) {
        wxBusyCursor busy;
        m_probe_thread.join();
    }

    if (m_device_sel < 0 || m_device_sel >= (int) m_devices.size()) {
        apply_device_status();
        return;
    }
    // A device saved before the store kept the model: the dialog knows it (the model key is the
    // preset's printer_model), and the Elegoo probe asks a CANVAS only of a Centauri Carbon 1.
    PrintHostDevices::Device d = m_devices[m_device_sel];
    if (d.printer_model.empty())
        d.printer_model = !m_printer_model.empty() ? m_printer_model : m_model_key;

    if (!PrintHostDevices::probe_on_worker(d.host_type)) {
        {
            wxBusyCursor wait;
            // A QIDI Box printer's Moonraker can take longer than 3 s (a real one timed out at 3 s),
            // and a probe that times out means no Box rows and no mapping.
            const int timeout = std::max(PrintHostDevices::probe_timeout_for(d.printer_model),
                                         PrintHostDevices::probe_timeout_for(m_printer_model));
            m_device_status = PrintHostDevices::probe(d, timeout);
        }
        apply_device_status();
        return;
    }

    if (!m_probe_token)
        m_probe_token = std::make_shared<ProbeToken>();
    int gen = 0;
    {
        std::lock_guard<std::mutex> lock(m_probe_token->mtx);
        gen = ++m_probe_token->gen;
    }
    if (m_device_note) {
        m_device_note->SetLabel(_L("Checking printer..."));
        m_device_note->Wrap(note_wrap_width());
        m_device_note->Show(true);
    }
    rebuild_mapping_rows();
    rebuild_creality_options();
    rebuild_qidi_options();
    rebuild_vendor_options();
    update_mapping_enabled();
    content_sizer->Layout();
    Layout();
    Fit();

    m_probe_pending = true;
    set_send_enabled(false);

    auto token     = m_probe_token;
    m_probe_thread = std::thread([token, gen, d]() {
        PrintHostDevices::Status st;
        try {
            st = PrintHostDevices::probe(d, 1);
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(error) << "PrintHostSendDialog: Creality probe failed: " << e.what();
            st.probed = true;
            st.error  = e.what();
            st.note   = L("this printer did not answer");
        } catch (...) {
            st.probed = true;
            st.note   = L("this printer did not answer");
        }
        {
            std::lock_guard<std::mutex> lock(token->mtx);
            if (!token->alive || token->gen != gen)
                return;
        }
        if (!wxTheApp)
            return;
        wxGetApp().CallAfter([token, gen, st]() {
            {
                std::lock_guard<std::mutex> lock(token->mtx);
                if (!token->alive || token->gen != gen)
                    return;
            }
            // Find the still-open send dialog that owns this token rather than capturing `this`
            // across a possible close. The token lock is released before apply_device_status()
            // (same UI thread as the destructor, which clears alive first).
            for (wxWindowList::compatibility_iterator node = wxTopLevelWindows.GetFirst(); node; node = node->GetNext()) {
                auto* dlg = dynamic_cast<PrintHostSendDialog*>(node->GetData());
                if (!dlg || dlg->m_probe_token != token)
                    continue;
                dlg->m_device_status = st;
                dlg->apply_device_status();
                break;
            }
        });
    });
}

// One row per filament this plate actually uses: its colour, its type, and where it goes. Only when
// the printer named what is in its slots - a bare list of tools tells nobody anything.
void PrintHostSendDialog::rebuild_mapping_rows()
{
    if (!m_mapping_panel || !m_mapping_sizer)
        return;
    m_filament_map = nullptr;
    m_mapping_choices.clear();
    m_mapping_filament.clear();
    m_mapping_sizer->Clear(true);

    // A QIDI Box answer that does not add up is never offered for mapping: no slot number in it is
    // trusted (the device note says why, and the start is refused as upload only).
    const bool can_map = m_device_status.slots_have_filaments && !m_device_status.slots.empty() && !m_plate_filaments.empty() &&
                         !m_device_status.qidi_box_inconsistent;
    if (!can_map) {
        m_mapping_panel->Show(false);
        m_mapping_panel->Layout();
        update_mapping_note(); // no rows, no warnings
        return;
    }

    if (use_third_party_map_panel()) {
        rebuild_third_party_map_rows();
        return;
    }

    auto* grid = new wxFlexGridSizer(3, FromDIP(4), FromDIP(8));
    grid->AddGrowableCol(2, 1);
    m_mapping_sizer->Add(grid, 0, wxEXPAND);

    wxArrayString slot_labels;
    slot_labels.Add(_L("As sliced"));
    for (const PrintHostDevices::Slot& s : m_device_status.slots) {
        wxString l = from_u8(s.label());
        if (!s.vendor.empty())
            l += " " + from_u8(s.vendor);
        slot_labels.Add(l);
    }

    for (const SendPlateFilament& f : m_plate_filaments) {
        if (!f.used)
            continue;
        auto* swatch = new wxPanel(m_mapping_panel, wxID_ANY, wxDefaultPosition, wxSize(FromDIP(16), FromDIP(16)));
        swatch->SetBackgroundColour(swatch_colour(f.colour));
        grid->Add(swatch, 0, wxALIGN_CENTER_VERTICAL);

        wxString name = format_wxstr(_L("Filament %1%"), f.index + 1);
        if (!f.type.empty())
            name += "  " + from_u8(f.type);
        grid->Add(new wxStaticText(m_mapping_panel, wxID_ANY, name), 0, wxALIGN_CENTER_VERTICAL);

        auto* choice = new wxChoice(m_mapping_panel, wxID_ANY, wxDefaultPosition, wxDefaultSize, slot_labels);
        // Auto-match: the dialog's own choice when it has one (the Elegoo dialog's remembered
        // mapping), else the closest colour among the slots that have something in them, the same
        // rule the Snapmaker LAN path uses. "As sliced" whenever nothing is close enough to be obvious.
        // A QIDI Box matches by material first and never by colour alone (auto_match_slot).
        const int  preset_pos = preselect_slot(f);
        const bool preset_ok  = preset_pos >= 0 && preset_pos < (int) m_device_status.slots.size();
        const int  best       = preset_ok ? preset_pos + 1 : mapping_auto_match_choice(m_device_status, f);
        choice->SetSelection(best);
        choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { update_mapping_note(); });
        grid->Add(choice, 1, wxEXPAND);
        m_mapping_choices.push_back(choice);
        m_mapping_filament.push_back(f.index);
    }

    m_mapping_panel->Show(!m_mapping_choices.empty());
    m_mapping_panel->Layout();
    update_mapping_note();
}

void PrintHostSendDialog::rebuild_third_party_map_rows()
{
    ThirdPartyFilamentMapModel model;
    for (const SendPlateFilament& f : m_plate_filaments) {
        if (!f.used)
            continue;
        ThirdPartySlicerFilament sf;
        sf.index     = f.index;
        sf.colour    = f.colour;
        sf.type      = f.type;
        sf.name      = f.alias;
        sf.nozzle_id = f.nozzle_id;
        model.filaments.push_back(std::move(sf));
        m_mapping_filament.push_back(f.index);
    }
    model.slots     = third_party_slots_from(m_device_status.slots, m_device_status.mmu_grouped());
    model.read_only = third_party_map_read_only();
    model.mapping.resize(model.filaments.size(), -1);
    // Always filled, including read-only: the cards show the match, but encode_filament_mapping() /
    // filament_mapping() return empty when read_only.
    for (size_t i = 0; i < model.filaments.size(); ++i) {
        const SendPlateFilament* f = plate_filament(model.filaments[i].index);
        if (!f)
            continue;
        // The remembered slot first (Elegoo), else the closest colour - or, on a QIDI Box, the
        // filament's own material first and never colour alone. Same rule as the wxChoice rows.
        model.mapping[i] = initial_slot_position(m_device_status.slots, preselect_slot(*f), f->colour, f->type,
                                                 m_device_status.qidi_box);
        // A Creality CFS: the remembered slot, else Creality's own material-first rank (CFS
        // type+colour, CFS type, then the external spool holder), as Creality Print picks.
        if (m_device_status.cfs) {
            const int pre = preselect_slot(*f);
            model.mapping[i] = (pre >= 0 && pre < (int) m_device_status.slots.size()) ? pre
                                                                                     : mapping_auto_match_choice(m_device_status, *f) - 1;
        }
        // Happy Hare / AFC: nothing is sent, so show what the printer does without being told:
        // tool T<n> feeds from gate/lane n (its default tool-to-gate map), not a colour match.
        if (m_device_status.happy_hare || m_device_status.afc) {
            model.mapping[i] = -1;
            for (size_t p = 0; p < m_device_status.slots.size(); ++p)
                if (m_device_status.slots[p].index == model.filaments[i].index)
                    model.mapping[i] = (int) p;
        }
        // A K3 without a CFS likewise: T<n> prints from holder n, whatever its colour.
        if (m_device_status.k3_holders)
            model.mapping[i] = model.filaments[i].index >= 0 && model.filaments[i].index < (int) m_device_status.slots.size() ?
                                   model.filaments[i].index : -1;
    }

    m_filament_map = new ThirdPartyFilamentMapPanel(m_mapping_panel);
    m_filament_map->set_model(std::move(model), [this]() { update_mapping_note(); });
    m_mapping_sizer->Add(m_filament_map, 0, wxEXPAND);
    m_mapping_panel->Show(!m_mapping_filament.empty());
    m_mapping_panel->Layout();
    update_mapping_note();
}

void PrintHostSendDialog::rebuild_creality_options()
{
    if (!m_creality_panel || !m_creality_sizer)
        return;
    m_creality_sizer->Clear(true);
    m_creality_use_cfs = m_creality_calibrate = nullptr;

    const bool creality_host = (m_device_sel >= 0 && m_device_sel < (int) m_devices.size() &&
                                m_devices[m_device_sel].host_type == "crealityprint") ||
                               m_device_status.cfs;
    if (!creality_host) {
        m_creality_panel->Show(false);
        m_creality_panel->Layout();
        return;
    }

    const AppConfig* app_config = wxGetApp().app_config;
    auto remembered = [app_config](const char* key, bool fallback) {
        const std::string v = app_config ? app_config->get("recent", key) : std::string();
        return v.empty() ? fallback : v == "1";
    };
    auto add = [this](const wxString& label, const wxString& tip, bool value) {
        auto* box = new wxCheckBox(m_creality_panel, wxID_ANY, label);
        box->SetValue(value);
        box->SetToolTip(tip);
        m_creality_sizer->Add(box, 0, wxBOTTOM, FromDIP(4));
        return box;
    };

    m_creality_sizer->Add(new wxStaticText(m_creality_panel, wxID_ANY, _L("Print options") + ":"), 0, wxBOTTOM, FromDIP(4));
    // Not on a K3: with a CFS it always feeds from it (creality_use_cfs). The switch the other models
    // share, and what it remembers, stay as they are.
    if (m_device_status.cfs && !m_device_status.k3) {
        m_creality_use_cfs = add(_L("Use CFS"),
                                 _L("Feed the filaments from the CFS slots picked above. Untick it to print from the "
                                    "external spool instead."),
                                 remembered(CONFIG_KEY_CREALITY_CFS, true));
        m_creality_use_cfs->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { update_creality_mapping_enabled(); });
    }
    m_creality_calibrate = add(_L("Calibrate before printing"),
                               _L("Run the printer's self-test (enableSelfTest) before this print."),
                               remembered(CONFIG_KEY_CREALITY_CALIBRATE, false));
    m_creality_panel->Show(true);
    m_creality_panel->Layout();
}

void PrintHostSendDialog::update_creality_mapping_enabled()
{
    update_mapping_enabled();
}

std::map<std::string, std::string> PrintHostSendDialog::extendedInfo() const
{
    std::map<std::string, std::string> out;
    const bool creality = m_creality_use_cfs || m_creality_calibrate || m_device_status.cfs;
    if (!creality)
        return out;
    const bool use_cfs = PrintHostDevices::creality_use_cfs(m_device_status, m_creality_use_cfs != nullptr,
                                                            m_creality_use_cfs && m_creality_use_cfs->GetValue());
    out["useCFS"]         = use_cfs ? "1" : "0";
    out["enableSelfTest"] = (m_creality_calibrate && m_creality_calibrate->GetValue()) ? "1" : "0";
    if (!use_cfs)
        return out;
    std::vector<Slic3r::CrealityPrintModel::ColorMatchFilament> filaments;
    filaments.reserve(m_mapping_filament.size());
    for (int idx : m_mapping_filament) {
        const SendPlateFilament* f = plate_filament(idx);
        Slic3r::CrealityPrintModel::ColorMatchFilament row;
        row.index = idx;
        if (f) {
            row.type  = f->type;
            row.color = f->colour;
        }
        filaments.push_back(std::move(row));
    }
    std::vector<Slic3r::CrealityPrintModel::ColorMatchTarget> slots;
    slots.reserve(m_device_status.slots.size());
    for (const PrintHostDevices::Slot& s : m_device_status.slots) {
        Slic3r::CrealityPrintModel::ColorMatchTarget t;
        t.box_id      = s.cfs_box;
        t.material_id = s.cfs_material;
        t.type        = s.type;
        t.color       = s.color;
        slots.push_back(std::move(t));
    }
    auto matches = Slic3r::CrealityPrintModel::color_match_from_positions(mapping_choice_positions(), filaments, slots);
    out.insert(matches.begin(), matches.end());
    return out;
}

std::vector<int> PrintHostSendDialog::mapping_choice_positions() const
{
    if (m_filament_map)
        return m_filament_map->choice_positions();
    std::vector<int> out;
    for (const wxChoice* c : m_mapping_choices)
        out.push_back(c ? c->GetSelection() - 1 : -1); // 0 is "As sliced"
    return out;
}

const SendPlateFilament* PrintHostSendDialog::plate_filament(int index) const
{
    for (const SendPlateFilament& f : m_plate_filaments)
        if (f.index == index)
            return &f;
    return nullptr;
}

int PrintHostSendDialog::preselect_slot(const SendPlateFilament& f) const
{
    // Per-nozzle process P2: the tool the filament was sliced for (its nozzle, widths and process), when the printer
    // names that tool among its slots (a U1's toolheads). Box / MMU slots are not tools.
    if (f.assigned_tool < 0 || m_device_status.qidi_box || m_device_status.mmu_grouped())
        return -1;
    for (size_t p = 0; p < m_device_status.slots.size(); ++p)
        if (m_device_status.slots[p].unit < 0 && m_device_status.slots[p].index == f.assigned_tool)
            return int(p);
    return -1;
}

wxString PrintHostSendDialog::mapping_warning() const
{
    // Per-nozzle process P2: a filament sent to a tool whose nozzle is not the one it was sliced for prints at the
    // wrong widths. Only when the printer reports the tool's nozzle size.
    wxString text;
    const std::vector<int> positions = mapping_choice_positions();
    for (size_t row = 0; row < positions.size() && row < m_mapping_filament.size(); ++row) {
        const SendPlateFilament* f = plate_filament(m_mapping_filament[row]);
        if (f == nullptr || f->sliced_nozzle <= 0.)
            continue;
        const int pos = positions[row];
        double    nozzle = 0.;
        wxString  tool;
        if (pos >= 0 && pos < (int) m_device_status.slots.size()) {
            nozzle = m_device_status.slots[size_t(pos)].nozzle;
            tool   = from_u8(m_device_status.slots[size_t(pos)].label());
        } else if (f->assigned_tool >= 0 && f->assigned_tool != f->index) {
            // "As sliced" runs the filament on its own tool, not the one the project put it on.
            text += format_wxstr(_L("Filament %1% was sliced for T%2%, but \"As sliced\" prints it on T%3%."), f->index + 1,
                                 f->assigned_tool + 1, f->index + 1) + "\n";
            continue;
        }
        if (nozzle > 0. && std::abs(nozzle - f->sliced_nozzle) > 0.01)
            text += format_wxstr(_L("Filament %1% was sliced for a %2% mm nozzle, but %3% has a %4% mm nozzle."), f->index + 1,
                                 from_u8(format_diameter_to_str(f->sliced_nozzle)), tool, from_u8(format_diameter_to_str(nozzle))) + "\n";
    }
    if (!text.empty() && text.Last() == '\n')
        text.RemoveLast();
    return text;
}

wxString PrintHostSendDialog::third_party_mismatch_warning() const
{
    return m_filament_map ? m_filament_map->mismatch_warning() : wxString();
}

void PrintHostSendDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    MsgDialog::on_dpi_changed(suggested_rect);
    if (m_filament_map)
        m_filament_map->msw_rescale();
    Layout();
    Fit();
    Refresh();
}

void PrintHostSendDialog::on_sys_color_changed()
{
    if (m_filament_map)
        m_filament_map->sys_color_changed();
    if (m_mapping_note)
        m_mapping_note->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#E8A33D")));
#ifdef _WIN32
    wxGetApp().UpdateDlgDarkUI(this);
#endif
    Refresh();
}

void PrintHostSendDialog::update_mapping_note()
{
    if (!m_mapping_note)
        return;
    // No rows (the printer named no filaments): no warnings either. Overrides of mapping_warning()
    // can then assume there is a mapping to judge.
    wxString text;
    if (!m_mapping_filament.empty()) {
        append_unique_mapping_lines(text, mapping_warning());
        if (m_device_status.qidi_box) {
            // A QIDI Box: say before the click which filament has no slot or a slot of another
            // material. These lines replace the swatch map's own type/colour mismatch lines, which
            // would say the same thing twice.
            if (!m_qidi_use_box || m_qidi_use_box->GetValue()) {
                bool unmapped = false, mismatched = false;
                append_unique_mapping_lines(text, qidi_mapping_problems(unmapped, mismatched));
            }
        } else {
            append_unique_mapping_lines(text, third_party_mismatch_warning());
        }
    }
    // A K3 says before the click what keeps the print from starting, or will be asked about.
    if (m_device_status.k3) {
        std::vector<PrintHostDevices::K3SendProblem> problems = k3_problems();
        const bool blocked = std::any_of(problems.begin(), problems.end(), [](const PrintHostDevices::K3SendProblem& p) { return p.blocks; });
        // mapping_warning() above already named the slot whose nozzle has another size.
        problems.erase(std::remove_if(problems.begin(), problems.end(),
                                      [](const PrintHostDevices::K3SendProblem& p) {
                                          return p.kind == PrintHostDevices::K3SendProblem::Kind::SlotNozzle;
                                      }),
                       problems.end());
        append_unique_mapping_lines(text, k3_problem_lines(problems));
        if (blocked)
            append_unique_mapping_lines(text, _L("This plate can be uploaded, but not started like this."));
    }
    const bool     was  = m_mapping_note->IsShown();
    m_mapping_note->SetLabel(text);
    m_mapping_note->Wrap(note_wrap_width());
    m_mapping_note->Show(!text.IsEmpty());
    if (was != !text.IsEmpty() || !text.IsEmpty()) {
        content_sizer->Layout();
        Layout();
        Fit();
    }
}

// QIDIStudio's print options, for a printer that answered as QIDI firmware. Each one goes to the
// printer just before the print starts (PrintHost.cpp's perform_job), the way QIDIStudio's own
// SelectMachine sends them, because the firmware keeps the last value it was given: a send that
// says nothing leaves the bed leveling, timelapse and Box on whatever the previous print used.
void PrintHostSendDialog::rebuild_qidi_options()
{
    if (!m_qidi_panel || !m_qidi_sizer)
        return;
    m_qidi_sizer->Clear(true);
    m_qidi_use_box = m_qidi_leveling = m_qidi_timelapse = m_qidi_polar_cooler = nullptr;
    // A Box-capable QIDI that did not answer still gets its options, from the profile: they are
    // remembered as usual and go out at send time only if the printer answers then (the queue
    // reads its state first and stops the send, saying so, when it does not).
    m_qidi_blind = !m_device_status.qidi &&
                   PrintHostDevices::qidi_send_policy(qidi_send_facts()) == PrintHostDevices::QidiSendPolicy::UploadOnlyNoProbe;
    if (!m_device_status.qidi && !m_qidi_blind) {
        m_qidi_panel->Show(false);
        m_qidi_panel->Layout();
        return;
    }

    const AppConfig* app_config = wxGetApp().app_config;
    auto stored = [app_config](const char* key) { return app_config ? app_config->get("recent", key) : std::string(); };
    const PrintHostDevices::QidiOptionDefaults defaults =
        PrintHostDevices::qidi_option_defaults(m_device_status, stored(CONFIG_KEY_QIDI_LEVELING), stored(CONFIG_KEY_QIDI_TIMELAPSE),
                                               stored(CONFIG_KEY_QIDI_POLAR));
    auto add = [this](const wxString& label, const wxString& tip, bool value) {
        auto* box = new wxCheckBox(m_qidi_panel, wxID_ANY, label);
        box->SetValue(value);
        box->SetToolTip(tip);
        m_qidi_sizer->Add(box, 0, wxBOTTOM, FromDIP(4));
        return box;
    };

    m_qidi_sizer->Add(new wxStaticText(m_qidi_panel, wxID_ANY, _L("Print options") + ":"), 0, wxBOTTOM, FromDIP(4));
    if (m_device_status.qidi_box || m_qidi_blind) {
        m_qidi_use_box = add(_L("Use QIDI Box"),
                             _L("Feed the filaments from the QIDI Box slots picked above. Untick it to print from the "
                                "spool on the extruder instead."),
                             defaults.use_box || m_qidi_blind); // unread: on, never a silent spool print
        m_qidi_use_box->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { update_mapping_enabled(); });
    }
    m_qidi_leveling = add(_L("Auto bed leveling"),
                          _L("Probe a fresh bed mesh before this print. Untick it to use the mesh the printer has saved."),
                          defaults.bed_leveling);
    m_qidi_timelapse = add(_L("Timelapse"),
                           _L("Record a timelapse of this print with the printer's camera."),
                           defaults.timelapse);
    if (m_device_status.qidi_polar_cooler ||
        (m_qidi_blind && (PrintHostDevices::qidi_polar_cooler_model(m_printer_model) ||
                          PrintHostDevices::qidi_polar_cooler_model(m_model_key))))
        m_qidi_polar_cooler = add(_L("Polar cooler"),
                                  _L("Cool the extruder during the print, which keeps the filament from softening or "
                                     "clogging inside it."),
                                  defaults.polar_cooler);
    m_qidi_panel->Show(true);
    m_qidi_panel->Layout();
}

void PrintHostSendDialog::update_mapping_enabled()
{
    const bool on = (!m_qidi_use_box || m_qidi_use_box->GetValue()) &&
                    (!m_creality_use_cfs || m_creality_use_cfs->GetValue());
    if (m_filament_map)
        m_filament_map->set_mapping_enabled(on);
    for (wxChoice* choice : m_mapping_choices)
        choice->Enable(on);
    update_mapping_note(); // the QIDI Box / Use CFS lines follow the switch
}

void PrintHostSendDialog::init()
{
    const auto& path = m_path;
    const auto& storage_paths = m_paths;
    const auto& post_actions = m_post_actions;
    const auto& storage_names = m_storage_names;
    m_switch_to_device_tab = true;

    const AppConfig* app_config = wxGetApp().app_config;

    // The target before the file name: which of this model's printers this plate is going to.
    build_device_ui();

    auto *label_dir_hint = new wxStaticText(this, wxID_ANY, _L("The special characters #, *, ;, \\, :, \", <, >, and | are removed from the file name automatically."));
    label_dir_hint->Wrap(CONTENT_WIDTH * wxGetApp().em_unit());

    content_sizer->Add(txt_filename, 0, wxEXPAND);
    content_sizer->Add(label_dir_hint);
    content_sizer->AddSpacer(VERT_SPACING);

    // Snapmaker tool changers: the printer's own PRINT_END unloads the filaments this job used, if
    // it is told to before the job starts. The printer preset holds the default; this is where a
    // single print overrides it, which is the only place a person actually decides it.
    if (m_offer_unload) {
        m_check_unload = new wxCheckBox(this, wxID_ANY, _L("Unload filaments after print"));
        m_check_unload->SetValue(m_unload_default);
        m_check_unload->SetToolTip(_L("The printer unloads the toolheads this print used once it has finished, "
                                      "skipping any that holds a flexible filament. The printer preset sets the "
                                      "default; this box changes it for this print only."));
        content_sizer->Add(m_check_unload, 0, wxBOTTOM, VERT_SPACING);
    }
    add_print_options();
    
    if (combo_groups != nullptr) {
        // Repetier specific: Show a selection of file groups.
        auto *label_group = new wxStaticText(this, wxID_ANY, _L("Group"));
        content_sizer->Add(label_group);
        content_sizer->Add(combo_groups, 0, wxBOTTOM, 2*VERT_SPACING);        
        wxString recent_group = from_u8(app_config->get("recent", CONFIG_KEY_GROUP));
        if (! recent_group.empty())
            combo_groups->SetValue(recent_group);
    }

    if (combo_storage != nullptr) {
        // PrusaLink specific: User needs to choose a storage
        auto* label_group = new wxStaticText(this, wxID_ANY, _L("Upload to storage") + ":");
        content_sizer->Add(label_group);
        content_sizer->Add(combo_storage, 0, wxBOTTOM, 2 * VERT_SPACING);
        combo_storage->SetValue(storage_names.front());
        wxString recent_storage = from_u8(app_config->get("recent", CONFIG_KEY_STORAGE));
        if (!recent_storage.empty())
            combo_storage->SetValue(recent_storage); 
    } else if (storage_names.GetCount() == 1){
        // PrusaLink specific: Show which storage has been detected.
        auto* label_group = new wxStaticText(this, wxID_ANY, _L("Upload to storage") + ": " + storage_names.front());
        content_sizer->Add(label_group);
        m_preselected_storage = storage_paths.front();
    }


    wxString recent_path = from_u8(app_config->get("recent", CONFIG_KEY_PATH));
    if (recent_path.Length() > 0 && recent_path[recent_path.Length() - 1] != '/') {
        recent_path += '/';
    }
    recent_path += path.filename().wstring();
    // The project name can carry characters the host dislikes (# * ; ...): they are removed from
    // the pre-filled name here, so the user is not asked to fix it.
    recent_path = from_u8(Slic3r::sanitize_upload_filename(into_u8(recent_path), Slic3r::upload_name_rules::print_host(),
                                                           upload_fallback_stem(path)));
    // The selected part is the file name's stem (the folder prefix and the extension stay out of it).
    const int  last_slash_pos = recent_path.Find('/', true);
    const auto recent_path_len = last_slash_pos == wxNOT_FOUND ? size_t(0) : size_t(last_slash_pos + 1);
    const int  last_dot_pos   = recent_path.Find('.', true);
    const auto stem_len       = (last_dot_pos != wxNOT_FOUND && size_t(last_dot_pos) > recent_path_len) ?
                                    size_t(last_dot_pos) - recent_path_len :
                                    recent_path.Length() - recent_path_len;

    txt_filename->SetValue(recent_path);


    /*auto checkbox_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto checkbox       = new ::CheckBox(this, wxID_APPLY);
    checkbox->SetValue(m_switch_to_device_tab);
    checkbox->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) {
        m_switch_to_device_tab = e.IsChecked();
        e.Skip();
    });
    checkbox_sizer->Add(checkbox, 0, wxALL | wxALIGN_CENTER, FromDIP(2));

    auto checkbox_text = new wxStaticText(this, wxID_ANY, _L("Switch to Device tab after upload."), wxDefaultPosition, wxDefaultSize, 0);
    checkbox_sizer->Add(checkbox_text, 0, wxALL | wxALIGN_CENTER, FromDIP(2));
    checkbox_text->SetFont(::Label::Body_13);
    checkbox_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
    content_sizer->Add(checkbox_sizer);
    content_sizer->AddSpacer(VERT_SPACING);*/
    
    if (size_t extension_start = recent_path.find_last_of('.'); extension_start != std::string::npos)
        m_valid_suffix = recent_path.substr(extension_start);
    // .gcode suffix control
    auto validate_path = [this](const wxString &typed) -> bool {
        // Characters the host dislikes (# * ; ...) are removed from what the user typed, without a
        // prompt; the field shows the cleaned name that is then sent.
        wxString path = from_u8(Slic3r::sanitize_upload_filename(into_u8(typed), Slic3r::upload_name_rules::print_host(),
                                                                 upload_fallback_stem(m_path)));
        if (path != typed)
            txt_filename->SetValue(path);

        if (! path.Lower().EndsWith(m_valid_suffix.Lower())) {
            MessageDialog msg_wingow(this, wxString::Format(_L("Upload filename doesn't end with \"%s\". Do you wish to continue?"), m_valid_suffix), wxString(SLIC3R_APP_NAME), wxYES | wxNO);
            if (msg_wingow.ShowModal() == wxID_NO)
                return false;
        }
        return true;
    };

    auto* btn_ok = add_button(wxID_OK, true, _L("Upload"));
    btn_ok->Bind(wxEVT_BUTTON, [this, validate_path](wxCommandEvent&) {
        sentryReportLog(SENTRY_LOG_TRACE, BP_UPLOAD, BP_UPLOAD);
        if (validate_path(txt_filename->GetValue())) {
            post_upload_action = PrintHostPostUploadAction::None;
            EndDialog(wxID_OK);
        }
    });
    txt_filename->SetFocus();
    
    // if (post_actions.has(PrintHostPostUploadAction::QueuePrint)) {
    //     auto* btn_print = add_button(wxID_ADD, false, _L("Upload to Queue"));
    //     btn_print->Bind(wxEVT_BUTTON, [this, validate_path](wxCommandEvent&) {
    //         if (validate_path(txt_filename->GetValue())) {
    //             post_upload_action = PrintHostPostUploadAction::QueuePrint;
    //             EndDialog(wxID_OK);
    //         }
    //         });
    // }

    if (post_actions.has(PrintHostPostUploadAction::StartPrint)) {
        auto* btn_print = add_button(wxID_YES, false, _L("Upload and Print"));
        btn_print->Bind(wxEVT_BUTTON, [this, validate_path](wxCommandEvent&) {
            sentryReportLog(SENTRY_LOG_TRACE, BP_UPLOAD_AND_PRINT, BP_UPLOAD_AND_PRINT);
            if (validate_path(txt_filename->GetValue())) {
                post_upload_action = PrintHostPostUploadAction::StartPrint;
                // A QIDI Box printer is never started on its stale slot mapping (it may turn the
                // send into an upload only, or keep the dialog open).
                if (!confirm_qidi_start())
                    return;
                EndDialog(wxID_OK);
            }
        });
    }
    if (m_probe_pending)
        set_send_enabled(false);
    add_work_list_button(validate_path);

    // if (post_actions.has(PrintHostPostUploadAction::StartSimulation)) {
    //     // Using wxID_MORE as a button identifier to be different from the other buttons, wxID_MORE has no other meaning here.
    //     auto* btn_simulate = add_button(wxID_MORE, false, _L("Upload and Simulate"));
    //     btn_simulate->Bind(wxEVT_BUTTON, [this, validate_path](wxCommandEvent&) {
    //         if (validate_path(txt_filename->GetValue())) {
    //             post_upload_action = PrintHostPostUploadAction::StartSimulation;
    //             EndDialog(wxID_OK);
    //         }        
    //     });
    // }

    add_button(wxID_CANCEL,false, _L("Cancel"));
    update_print_button();
    finalize();

#ifdef __linux__
    // On Linux with GTK2 when text control lose the focus then selection (colored background) disappears but text color stay white
    // and as a result the text is invisible with light mode
    // see https://github.com/prusa3d/PrusaSlicer/issues/4532
    // Workaround: Unselect text selection explicitly on kill focus
    txt_filename->Bind(wxEVT_KILL_FOCUS, [this](wxEvent& e) {
        e.Skip();
        txt_filename->SetInsertionPoint(txt_filename->GetLastPosition());
    }, txt_filename->GetId());
#endif /* __linux__ */

    Bind(wxEVT_SHOW, [=](const wxShowEvent &) {
        // Another similar case where the function only works with EVT_SHOW + CallAfter,
        // this time on Mac.
        CallAfter([=]() {
            txt_filename->SetInsertionPoint(0);
            txt_filename->SetSelection(recent_path_len, recent_path_len + stem_len);
        });
    });
}

void PrintHostSendDialog::add_work_list_button(const std::function<bool(const wxString&)>& validate)
{
    if (!m_offer_work_list)
        return;
    auto* btn = add_button(ID_ADD_TO_WORK_LIST, false, _L("Add to Work List"));
    btn->SetToolTip(_L("Queue this plate in the Work List for this printer instead of sending it now. Nothing is sent or started."));
    btn->Bind(wxEVT_BUTTON, [this, validate](wxCommandEvent&) {
        if (validate(txt_filename->GetValue())) {
            // The queued job will print, so "Unload filaments after print" counts (unload_at_end()).
            post_upload_action = PrintHostPostUploadAction::StartPrint;
            EndDialog(ID_ADD_TO_WORK_LIST);
        }
    });
}

fs::path PrintHostSendDialog::filename() const
{
    return into_path(txt_filename->GetValue());
}

PrintHostPostUploadAction PrintHostSendDialog::post_action() const
{
    return post_upload_action;
}

std::string PrintHostSendDialog::group() const
{
     if (combo_groups == nullptr) {
         return "";
     } else {
         wxString group = combo_groups->GetValue();
         return into_u8(group);
    }
}

std::string PrintHostSendDialog::storage() const
{
    if (!combo_storage)
        return GUI::format("%1%", m_preselected_storage);
    if (combo_storage->GetSelection() < 0 || combo_storage->GetSelection() >= int(m_paths.size()))
        return {};
    return into_u8(m_paths[combo_storage->GetSelection()]);
}

void PrintHostSendDialog::EndModal(int ret)
{
    if (ret == wxID_OK) {
        // Persist path and print settings
        wxString path = txt_filename->GetValue();
        int last_slash = path.Find('/', true);
		if (last_slash == wxNOT_FOUND)
			path.clear();
		else
            path = path.SubString(0, last_slash);
                
		AppConfig *app_config = wxGetApp().app_config;
		app_config->set("recent", CONFIG_KEY_PATH, into_u8(path));

        if (combo_groups != nullptr) {
            wxString group = combo_groups->GetValue();
            app_config->set("recent", CONFIG_KEY_GROUP, into_u8(group));
        }
        if (combo_storage != nullptr) {
            wxString storage = combo_storage->GetValue();
            app_config->set("recent", CONFIG_KEY_STORAGE, into_u8(storage));
        }
        if (m_creality_use_cfs)
            app_config->set("recent", CONFIG_KEY_CREALITY_CFS, m_creality_use_cfs->GetValue() ? "1" : "0");
        if (m_creality_calibrate)
            app_config->set("recent", CONFIG_KEY_CREALITY_CALIBRATE, m_creality_calibrate->GetValue() ? "1" : "0");
        if (m_qidi_leveling)
            app_config->set("recent", CONFIG_KEY_QIDI_LEVELING, m_qidi_leveling->GetValue() ? "1" : "0");
        if (m_qidi_timelapse)
            app_config->set("recent", CONFIG_KEY_QIDI_TIMELAPSE, m_qidi_timelapse->GetValue() ? "1" : "0");
        if (m_qidi_polar_cooler)
            app_config->set("recent", CONFIG_KEY_QIDI_POLAR, m_qidi_polar_cooler->GetValue() ? "1" : "0");
    }

    MsgDialog::EndModal(ret);
}

FlashforgePrintHostSendDialog::FlashforgePrintHostSendDialog(const fs::path&             path,
                                                             PrintHostPostUploadActions  post_actions,
                                                             const wxArrayString&        groups,
                                                             const wxArrayString&        storage_paths,
                                                             const wxArrayString&        storage_names,
                                                             bool                        switch_to_device_tab,
                                                             const Slic3r::Flashforge*   host,
                                                             bool                        supports_material_station,
                                                             std::vector<Slic3r::FlashforgeMaterialSlot> slots,
                                                             const std::vector<FilamentInfo>& project_filaments)
    : PrintHostSendDialog(path, post_actions, groups, storage_paths, storage_names, switch_to_device_tab)
    , m_host(host)
    , m_slots(std::move(slots))
    , m_project_filaments(project_filaments)
{
    m_supports_material_station = supports_material_station;
    m_slots_loaded = !m_slots.empty();
}

void FlashforgePrintHostSendDialog::init()
{
    const AppConfig* app_config = wxGetApp().app_config;
    const auto&      path       = m_path;

    std::string leveling = app_config->get("recent", CONFIG_KEY_LEVELING);
    if (!leveling.empty())
        m_leveling_before_print = leveling == "1";

    std::string timelapse = app_config->get("recent", CONFIG_KEY_TIMELAPSE);
    if (!timelapse.empty())
        m_time_lapse_video = timelapse == "1";

    // Both of these cost the user print time at the start of every job, so they stay off until
    // asked for and are then remembered like the rest of the send options.
    std::string flow_calibration = app_config->get("recent", CONFIG_KEY_FLOW_CALIBRATION);
    if (!flow_calibration.empty())
        m_flow_calibration = flow_calibration == "1";

    std::string first_layer_inspection = app_config->get("recent", CONFIG_KEY_FIRST_LAYER_INSPECTION);
    if (!first_layer_inspection.empty())
        m_first_layer_inspection = first_layer_inspection == "1";

    // Flashforge local printing should default to IFS enabled when supported.
    // We don't revive an old stale "0" here.
    m_use_material_station = m_supports_material_station;
    if (m_supports_material_station && !app_config->has("recent", CONFIG_KEY_IFS))
        const_cast<AppConfig*>(app_config)->set("recent", CONFIG_KEY_IFS, "1");

    this->SetMinSize(wxSize(560, 420));

    auto* label_dir_hint = new wxStaticText(this, wxID_ANY, _L("Use forward slashes ( / ) as a directory separator if needed."));
    label_dir_hint->Wrap(CONTENT_WIDTH * wxGetApp().em_unit());
    content_sizer->Add(txt_filename, 0, wxEXPAND);
    content_sizer->Add(label_dir_hint);
    content_sizer->AddSpacer(VERT_SPACING);

    wxString recent_path = from_u8(app_config->get("recent", CONFIG_KEY_PATH));
    if (recent_path.Length() > 0 && recent_path[recent_path.Length() - 1] != '/')
        recent_path += '/';
    const auto recent_path_len = recent_path.Length();
    recent_path += path.filename().wstring();
    wxString stem(path.stem().wstring());
    const auto stem_len = stem.Length();
    txt_filename->SetValue(recent_path);

    {
        auto checkbox_sizer = new wxBoxSizer(wxHORIZONTAL);
        auto checkbox       = new ::CheckBox(this, wxID_APPLY);
        checkbox->SetValue(m_switch_to_device_tab);
        checkbox->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) {
            auto* source = dynamic_cast<::CheckBox*>(e.GetEventObject());
            if (source != nullptr)
                source->SetValue(e.IsChecked());
            m_switch_to_device_tab = e.IsChecked();
            e.Skip();
        });
        checkbox_sizer->Add(checkbox, 0, wxALL | wxALIGN_CENTER, FromDIP(2));

        auto checkbox_text = new wxStaticText(this, wxID_ANY, _L("Switch to Device tab after upload."));
        checkbox_text->SetFont(::Label::Body_13);
        checkbox_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
        checkbox_sizer->Add(checkbox_text, 0, wxALL | wxALIGN_CENTER, FromDIP(2));
        content_sizer->Add(checkbox_sizer);
        content_sizer->AddSpacer(VERT_SPACING);
    }

    m_flashforge_options_sizer = new wxBoxSizer(wxVERTICAL);

    auto add_option_checkbox = [this](wxBoxSizer* parent, const wxString& label, bool value, std::function<void(bool)> setter, ::CheckBox** out = nullptr) {
        auto row      = new wxBoxSizer(wxHORIZONTAL);
        auto checkbox = new ::CheckBox(this);
        checkbox->SetValue(value);
        checkbox->Bind(wxEVT_TOGGLEBUTTON, [setter](wxCommandEvent& e) {
            auto* source = dynamic_cast<::CheckBox*>(e.GetEventObject());
            if (source != nullptr)
                source->SetValue(e.IsChecked());
            setter(e.IsChecked());
            e.Skip();
        });
        row->Add(checkbox, 0, wxALL | wxALIGN_CENTER, FromDIP(2));

        auto text = new wxStaticText(this, wxID_ANY, label);
        text->SetFont(::Label::Body_13);
        text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
        row->Add(text, 0, wxALL | wxALIGN_CENTER, FromDIP(2));
        parent->Add(row);
        parent->AddSpacer(FromDIP(6));

        if (out != nullptr)
            *out = checkbox;
    };

    add_option_checkbox(m_flashforge_options_sizer, _L("Leveling before print"), m_leveling_before_print,
                        [this](bool checked) { m_leveling_before_print = checked; }, &m_checkbox_leveling);
    add_option_checkbox(m_flashforge_options_sizer, _L("Time-lapse"), m_time_lapse_video,
                        [this](bool checked) { m_time_lapse_video = checked; }, &m_checkbox_timelapse);
    add_option_checkbox(m_flashforge_options_sizer, _L("Flow dynamic control"), m_flow_calibration,
                        [this](bool checked) { m_flow_calibration = checked; }, &m_checkbox_flow_calibration);
    add_option_checkbox(m_flashforge_options_sizer, _L("First layer inspection"), m_first_layer_inspection,
                        [this](bool checked) { m_first_layer_inspection = checked; }, &m_checkbox_first_layer_inspection);

    if (m_checkbox_flow_calibration != nullptr)
        m_checkbox_flow_calibration->SetToolTip(_L("Run the printer's flow calibration before the print starts (FlashForge flowCalibration)."));
    if (m_checkbox_first_layer_inspection != nullptr)
        m_checkbox_first_layer_inspection->SetToolTip(_L("Let the printer check the first layer with its camera before carrying on (FlashForge firstLayerInspection)."));
    add_option_checkbox(m_flashforge_options_sizer, _L("Enable IFS"), m_use_material_station,
                        [this](bool checked) {
                            m_use_material_station = checked;
                            if (checked) {
                                ensure_slots_loaded();
                                rebuild_mapping_rows();
                            }
                            sync_mapping_section_visibility();
                        }, &m_checkbox_ifs);

    if (m_checkbox_ifs != nullptr && !m_supports_material_station)
        m_checkbox_ifs->Enable(false);

    m_status_text = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_status_text->SetFont(::Label::Body_12);
    m_flashforge_options_sizer->Add(m_status_text, 0, wxTOP | wxBOTTOM, FromDIP(4));

    m_mapping_section_sizer = new wxBoxSizer(wxVERTICAL);
    m_mapping_wrap_sizer    = new wxWrapSizer(wxHORIZONTAL, wxWRAPSIZER_DEFAULT_FLAGS);
    m_mapping_section_sizer->Add(m_mapping_wrap_sizer, 0, wxTOP | wxALIGN_LEFT, FromDIP(10));
    m_flashforge_options_sizer->Add(m_mapping_section_sizer, 0, wxEXPAND);

    content_sizer->Add(m_flashforge_options_sizer, 0, wxEXPAND);

    if (m_supports_material_station)
        m_status_text->SetLabel(wxString::Format(_L("Detected %d IFS slots on printer."), static_cast<int>(m_slots.size())));
    else
        m_status_text->SetLabel(_L("This printer does not report a material station."));

    rebuild_mapping_rows();
    sync_mapping_section_visibility();

    if (size_t extension_start = recent_path.find_last_of('.'); extension_start != std::string::npos)
        m_valid_suffix = recent_path.substr(extension_start);

    auto validate_path = [this](const wxString& filename) -> bool {
        if (!filename.Lower().EndsWith(m_valid_suffix.Lower())) {
            MessageDialog msg_wingow(this, wxString::Format(_L("Upload filename doesn't end with \"%s\". Do you wish to continue?"), m_valid_suffix),
                                     wxString(SLIC3R_APP_NAME), wxYES | wxNO);
            if (msg_wingow.ShowModal() == wxID_NO)
                return false;
        }
        return validate_before_close();
    };

    auto* btn_ok = add_button(wxID_OK, true, _L("Upload"));
    btn_ok->Bind(wxEVT_BUTTON, [this, validate_path](wxCommandEvent&) {
        if (validate_path(txt_filename->GetValue())) {
            post_upload_action = PrintHostPostUploadAction::None;
            EndDialog(wxID_OK);
        }
    });

    if (m_post_actions.has(PrintHostPostUploadAction::StartPrint)) {
        auto* btn_print = add_button(wxID_YES, false, _L("Upload and Print"));
        btn_print->Bind(wxEVT_BUTTON, [this, validate_path](wxCommandEvent&) {
            if (validate_path(txt_filename->GetValue())) {
                post_upload_action = PrintHostPostUploadAction::StartPrint;
                EndDialog(wxID_OK);
            }
        });
    }

    add_work_list_button(validate_path);
    add_button(wxID_CANCEL, false, _L("Cancel"));
    finalize();
    txt_filename->SetFocus();

#ifdef __linux__
    txt_filename->Bind(wxEVT_KILL_FOCUS, [this](wxEvent& e) {
        e.Skip();
        txt_filename->SetInsertionPoint(txt_filename->GetLastPosition());
    }, txt_filename->GetId());
#endif /* __linux__ */

    Bind(wxEVT_SHOW, [=](const wxShowEvent&) {
        CallAfter([=]() {
            txt_filename->SetInsertionPoint(0);
            txt_filename->SetSelection(recent_path_len, recent_path_len + stem_len);
        });
    });
}

void FlashforgePrintHostSendDialog::EndModal(int ret)
{
    if (ret == wxID_OK) {
        AppConfig* app_config = wxGetApp().app_config;
        app_config->set("recent", CONFIG_KEY_LEVELING, m_leveling_before_print ? "1" : "0");
        app_config->set("recent", CONFIG_KEY_TIMELAPSE, m_time_lapse_video ? "1" : "0");
        app_config->set("recent", CONFIG_KEY_FLOW_CALIBRATION, m_flow_calibration ? "1" : "0");
        app_config->set("recent", CONFIG_KEY_FIRST_LAYER_INSPECTION, m_first_layer_inspection ? "1" : "0");
        app_config->set("recent", CONFIG_KEY_IFS, m_use_material_station ? "1" : "0");
    }

    PrintHostSendDialog::EndModal(ret);
}

std::map<std::string, std::string> FlashforgePrintHostSendDialog::extendedInfo() const
{
    json mappings = json::array();
    int  mapped_count = 0;

    if (m_use_material_station) {
        for (const auto& row : m_mapping_rows) {
            auto* card = as_ff_map_widget(row.card);
            if (card == nullptr || row.tool_id < 0)
                continue;

            const int slot_id = card->selected_slot_id();
            if (slot_id <= 0)
                continue;

            const auto filament_it = std::find_if(m_project_filaments.begin(), m_project_filaments.end(), [&](const FilamentInfo& item) { return item.id == row.tool_id; });
            const auto slot_it     = std::find_if(m_slots.begin(), m_slots.end(), [&](const FlashforgeMaterialSlot& slot) { return slot.slot_id == slot_id; });
            if (filament_it == m_project_filaments.end() || slot_it == m_slots.end())
                continue;

            mappings.push_back({
                {"toolId", filament_it->id},
                {"slotId", slot_it->slot_id},
                {"materialName", slot_it->material_name},
                {"toolMaterialColor", filament_it->color},
                {"slotMaterialColor", slot_it->material_color}
            });
            ++mapped_count;
        }
    }

    return {
        {"levelingBeforePrint", m_leveling_before_print ? "1" : "0"},
        {"flowCalibration", m_flow_calibration ? "1" : "0"},
        {"firstLayerInspection", m_first_layer_inspection ? "1" : "0"},
        {"timeLapseVideo", m_time_lapse_video ? "1" : "0"},
        {"useMatlStation", m_use_material_station ? "1" : "0"},
        {"gcodeToolCnt", std::to_string(mapped_count)},
        {"materialMappings", mappings.dump()}
    };
}

void FlashforgePrintHostSendDialog::load_slots()
{
    m_slots.clear();
    m_slots_loaded = false;
    m_supports_material_station = false;

    if (m_host == nullptr) {
        m_status_text->SetLabel(_L("Flashforge host is not available."));
        return;
    }

    wxString msg;
    bool     supports_material_station = false;
    if (!m_host->fetch_material_slots(m_slots, &supports_material_station, msg)) {
        m_status_text->SetLabel(msg.empty() ? _L("Unable to read IFS slots from printer.") : msg);
        return;
    }

    m_supports_material_station = supports_material_station;
    m_slots_loaded = !m_slots.empty();
    m_use_material_station = m_supports_material_station;

    if (m_supports_material_station)
        m_status_text->SetLabel(wxString::Format(_L("Detected %d IFS slots on printer."), static_cast<int>(m_slots.size())));
    else
        m_status_text->SetLabel(_L("This printer does not report a material station."));
}

bool FlashforgePrintHostSendDialog::ensure_slots_loaded(bool force_reload)
{
    if (!force_reload && (m_slots_loaded || !m_supports_material_station))
        return m_slots_loaded;

    if (m_status_text != nullptr)
        m_status_text->SetLabel(_L("Loading IFS slots from printer..."));

    wxBusyCursor wait;
    load_slots();
    return m_slots_loaded;
}

void FlashforgePrintHostSendDialog::rebuild_mapping_rows()
{
    if (m_mapping_wrap_sizer == nullptr)
        return;

    m_mapping_wrap_sizer->Clear(true);
    m_mapping_rows.clear();

    if (m_project_filaments.empty()) {
        m_mapping_wrap_sizer->Add(new wxStaticText(this, wxID_ANY, _L("Slice the plate first to get project material information.")), 0, wxALL, FromDIP(2));
        return;
    }

    for (const auto& filament : m_project_filaments) {
        auto* card = new FlashforgeMaterialMapWidget(this, filament.id, to_wx_colour(filament.color), from_u8(filament.get_display_filament_type()),
                                                     [this](FlashforgeMaterialMapWidget* changed_card) {
                                                         if (changed_card == nullptr)
                                                             return;
                                                         for (auto& row : m_mapping_rows) {
                                                             if (row.card == changed_card) {
                                                                 refresh_mapping_card(row);
                                                                 break;
                                                             }
                                                         }
                                                     });
        m_mapping_wrap_sizer->Add(card, 0, wxRIGHT | wxBOTTOM | wxFIXED_MINSIZE, FromDIP(10));

        MappingRow row;
        row.tool_id = filament.id;
        row.card    = card;
        m_mapping_rows.push_back(row);
    }

    auto_assign_mappings();
}

void FlashforgePrintHostSendDialog::auto_assign_mappings()
{
    for (size_t idx = 0; idx < m_project_filaments.size() && idx < m_mapping_rows.size(); ++idx) {
        auto& filament = m_project_filaments[idx];
        auto* card     = as_ff_map_widget(m_mapping_rows[idx].card);
        if (card == nullptr)
            continue;

        const wxColour filament_color = to_wx_colour(filament.color);
        const Slic3r::FlashforgeMaterialSlot* best_slot = nullptr;
        long long best_distance = std::numeric_limits<long long>::max();

        for (const auto& slot : m_slots) {
            if (!slot.has_filament || !slot_matches_filament(slot, filament))
                continue;

            const long long distance = color_distance_sq(filament_color, to_wx_colour(slot.material_color));
            if (best_slot == nullptr || distance < best_distance) {
                best_slot = &slot;
                best_distance = distance;
            }
        }

        if (best_slot != nullptr)
            card->set_slot_selection(best_slot->slot_id, to_wx_colour(best_slot->material_color));
        else
            card->reset_slot();

        refresh_mapping_card(m_mapping_rows[idx]);
    }
}

void FlashforgePrintHostSendDialog::refresh_mapping_card(MappingRow& row)
{
    auto* card = as_ff_map_widget(row.card);
    if (card == nullptr)
        return;

    const auto* filament = find_filament_by_tool_id(row.tool_id);
    card->set_enable_mapping(m_use_material_station);
    card->update_popup_slots(m_slots, [this, filament](const FlashforgeMaterialSlot& slot) {
        return filament != nullptr && slot_matches_filament(slot, *filament);
    });

    if (card->selected_slot_id() <= 0) {
        card->reset_slot();
        return;
    }

    const auto* slot = find_slot_by_id(std::to_string(card->selected_slot_id()));
    if (slot == nullptr) {
        card->reset_slot();
        return;
    }

    card->set_slot_selection(slot->slot_id, to_wx_colour(slot->material_color));
}

void FlashforgePrintHostSendDialog::sync_mapping_section_visibility()
{
    if (m_mapping_section_sizer == nullptr)
        return;

    m_mapping_section_sizer->ShowItems(m_use_material_station && m_supports_material_station);
    if (wxSizer* sizer = GetSizer(); sizer != nullptr) {
        sizer->Layout();
        sizer->Fit(this);
        SetMinSize(GetBestSize());
    }
    Layout();
    Fit();
}

const Slic3r::FlashforgeMaterialSlot* FlashforgePrintHostSendDialog::find_slot_by_id(const std::string& slot_id_text) const
{
    const auto slot_it = std::find_if(m_slots.begin(), m_slots.end(), [&](const FlashforgeMaterialSlot& slot) { return std::to_string(slot.slot_id) == slot_id_text; });
    return slot_it == m_slots.end() ? nullptr : &(*slot_it);
}

const FilamentInfo* FlashforgePrintHostSendDialog::find_filament_by_tool_id(int tool_id) const
{
    const auto filament_it = std::find_if(m_project_filaments.begin(), m_project_filaments.end(), [&](const FilamentInfo& filament) { return filament.id == tool_id; });
    return filament_it == m_project_filaments.end() ? nullptr : &(*filament_it);
}

bool FlashforgePrintHostSendDialog::slot_matches_filament(const Slic3r::FlashforgeMaterialSlot& slot, const FilamentInfo& filament) const
{
    if (!slot.has_filament)
        return false;

    const std::string project_material = normalize_material(!filament.type.empty() ? filament.type : filament.get_display_filament_type());
    const std::string slot_material    = normalize_material(slot.material_name);
    return !project_material.empty() && !slot_material.empty() && project_material == slot_material;
}

bool FlashforgePrintHostSendDialog::validate_before_close()
{
    if (!m_use_material_station && m_project_filaments.size() > 1) {
        show_error(this, _L("This plate uses multiple materials. Enable IFS and assign each tool to a printer slot."));
        return false;
    }

    if (!m_use_material_station)
        return true;

    for (const auto& row : m_mapping_rows) {
        auto* card = as_ff_map_widget(row.card);
        if (card == nullptr || !card->is_slot_selected()) {
            show_error(this, _L("Each project material must be assigned to an IFS slot before printing."));
            return false;
        }

        const auto*       slot         = find_slot_by_id(std::to_string(card->selected_slot_id()));
        const auto*       filament     = find_filament_by_tool_id(row.tool_id);
        if (slot == nullptr || filament == nullptr || !slot->has_filament) {
            show_error(this, _L("Each project material must be assigned to a loaded IFS slot before printing."));
            return false;
        }

        if (!slot_matches_filament(*slot, *filament)) {
            show_error(this, _L("Each project material must match the material loaded in the selected IFS slot."));
            return false;
        }
    }

    return true;
}

std::string FlashforgePrintHostSendDialog::normalize_material(const std::string& material) const
{
    std::string normalized = boost::to_upper_copy(material);
    normalized.erase(std::remove_if(normalized.begin(), normalized.end(), [](unsigned char ch) { return !Slic3r::is_ascii_alnum(ch); }), normalized.end());

    if (normalized.empty())
        return {};

    if (normalized.find("SILK") != std::string::npos)
        return "SILK";

    if (normalized.find("PLA") != std::string::npos && normalized.find("CF") != std::string::npos)
        return "PLACF";
    if (normalized.find("PETG") != std::string::npos && normalized.find("CF") != std::string::npos)
        return "PETGCF";

    if (normalized == "PLA" || normalized == "PLA+" || normalized == "PLAPLUS")
        return "PLA";
    if (normalized.find("PLA") != std::string::npos)
        return "PLA";

    if (normalized == "ABS" || normalized.find("ABS") != std::string::npos)
        return "ABS";
    if (normalized == "ASA" || normalized.find("ASA") != std::string::npos)
        return "ABS";

    if (normalized.find("PETG") != std::string::npos)
        return "PETG";

    if (normalized.find("TPU") != std::string::npos || normalized.find("TPE") != std::string::npos || normalized.find("FLEX") != std::string::npos)
        return "TPU";

    return normalized;
}

wxColour FlashforgePrintHostSendDialog::to_wx_colour(const std::string& color) const
{
    wxColour wx_color(from_u8(color));
    if (wx_color.IsOk())
        return wx_color;

    std::string normalized = boost::trim_copy(color);
    if (boost::istarts_with(normalized, "0x"))
        normalized = normalized.substr(2);
    if (!normalized.empty() && normalized.front() == '#')
        normalized.erase(normalized.begin());

    if (normalized.size() == 8) {
        auto hex_to_byte = [](char hi, char lo) -> int {
            auto hex_val = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int h = hex_val(hi);
            const int l = hex_val(lo);
            return (h < 0 || l < 0) ? -1 : h * 16 + l;
        };

        const int r = hex_to_byte(normalized[0], normalized[1]);
        const int g = hex_to_byte(normalized[2], normalized[3]);
        const int b = hex_to_byte(normalized[4], normalized[5]);
        const int a = hex_to_byte(normalized[6], normalized[7]);
        if (r >= 0 && g >= 0 && b >= 0 && a >= 0)
            return wxColour(r, g, b, a);
    }

    if (normalized.size() == 6) {
        wx_color = wxColour("#" + from_u8(normalized));
        if (wx_color.IsOk())
            return wx_color;
    }

    return wxColour("#999999");
}

wxDEFINE_EVENT(EVT_PRINTHOST_PROGRESS, PrintHostQueueDialog::Event);
wxDEFINE_EVENT(EVT_PRINTHOST_ERROR,    PrintHostQueueDialog::Event);
wxDEFINE_EVENT(EVT_PRINTHOST_CANCEL,   PrintHostQueueDialog::Event);
wxDEFINE_EVENT(EVT_PRINTHOST_INFO,  PrintHostQueueDialog::Event);

PrintHostQueueDialog::Event::Event(wxEventType eventType, int winid, size_t job_id)
    : wxEvent(winid, eventType)
    , job_id(job_id)
{}

PrintHostQueueDialog::Event::Event(wxEventType eventType, int winid, size_t job_id, int progress)
    : wxEvent(winid, eventType)
    , job_id(job_id)
    , progress(progress)
{}

PrintHostQueueDialog::Event::Event(wxEventType eventType, int winid, size_t job_id, wxString error)
    : wxEvent(winid, eventType)
    , job_id(job_id)
    , status(std::move(error))
{}

PrintHostQueueDialog::Event::Event(wxEventType eventType, int winid, size_t job_id, wxString tag, wxString status)
    : wxEvent(winid, eventType)
    , job_id(job_id)
    , tag(std::move(tag))
    , status(std::move(status))
{}

wxEvent *PrintHostQueueDialog::Event::Clone() const
{
    return new Event(*this);
}

PrintHostQueueDialog::PrintHostQueueDialog(wxWindow *parent)
    : DPIDialog(parent, wxID_ANY, _L("Print host upload queue"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    , on_progress_evt(this, EVT_PRINTHOST_PROGRESS, &PrintHostQueueDialog::on_progress, this)
    , on_error_evt(this, EVT_PRINTHOST_ERROR, &PrintHostQueueDialog::on_error, this)
    , on_cancel_evt(this, EVT_PRINTHOST_CANCEL, &PrintHostQueueDialog::on_cancel, this)
    , on_info_evt(this, EVT_PRINTHOST_INFO, &PrintHostQueueDialog::on_info, this)
{
    const auto em = GetTextExtent("m").x;

    auto *topsizer = new wxBoxSizer(wxVERTICAL);

    std::vector<int> widths;
    widths.reserve(7);
    if (!load_user_data(UDT_COLS, widths)) {
        widths.clear();
        for (size_t i = 0; i < 7; i++)
            widths.push_back(-1);
    }

    job_list = new wxDataViewListCtrl(this, wxID_ANY);

    // MSW DarkMode: workaround for the selected item in the list
    auto append_text_column = [this](const wxString& label, int width, wxAlignment align = wxALIGN_LEFT,
                                     int flags = wxDATAVIEW_COL_RESIZABLE | wxDATAVIEW_COL_SORTABLE) {
#ifdef _WIN32
            job_list->AppendColumn(new wxDataViewColumn(label, new TextRenderer(), job_list->GetColumnCount(), width, align, flags));
#else
            job_list->AppendTextColumn(label, wxDATAVIEW_CELL_INERT, width, align, flags);
#endif
    };

    // Note: Keep these in sync with Column
    append_text_column(_L("ID"), widths[0]);
    job_list->AppendProgressColumn(_L("Progress"),      wxDATAVIEW_CELL_INERT, widths[1], wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE | wxDATAVIEW_COL_SORTABLE);
    append_text_column(_L("Status"),widths[2]);
    append_text_column(_L("Host"),  widths[3]);
    append_text_column(_CTX(L_CONTEXT("Size", "OfFile"), "OfFile"), widths[4]);
    append_text_column(_L("Filename"),      widths[5]);
    append_text_column(_L("Message"), widths[6]);
    //append_text_column(_L("Error Message"), -1, wxALIGN_CENTER, wxDATAVIEW_COL_HIDDEN);
 
    auto *btnsizer = new wxBoxSizer(wxHORIZONTAL);
    btn_cancel = new wxButton(this, wxID_DELETE, _L("Cancel selected"));
    btn_cancel->Disable();
    btn_error = new wxButton(this, wxID_ANY, _L("Show error message"));
    btn_error->Disable();
    // Note: The label needs to be present, otherwise we get accelerator bugs on Mac
    auto *btn_close = new wxButton(this, wxID_CANCEL, _L("Close"));
    btnsizer->Add(btn_cancel, 0, wxRIGHT, SPACING);
    btnsizer->Add(btn_error, 0);
    btnsizer->AddStretchSpacer();
    btnsizer->Add(btn_close);

    topsizer->Add(job_list, 1, wxEXPAND | wxBOTTOM, SPACING);
    topsizer->Add(btnsizer, 0, wxEXPAND);
    SetSizer(topsizer);

    wxGetApp().UpdateDlgDarkUI(this);
    wxGetApp().UpdateDVCDarkUI(job_list);

    std::vector<int> size;
    SetSize(load_user_data(UDT_SIZE, size) ? wxSize(size[0] * em, size[1] * em) : wxSize(HEIGHT * em, WIDTH * em));

    Bind(wxEVT_SIZE, [this](wxSizeEvent& evt) {
        OnSize(evt); 
        save_user_data(UDT_SIZE | UDT_POSITION | UDT_COLS);
     });
    
    std::vector<int> pos;
    if (load_user_data(UDT_POSITION, pos))
        SetPosition(wxPoint(pos[0], pos[1]));

    Bind(wxEVT_MOVE, [this](wxMoveEvent& evt) {
        save_user_data(UDT_SIZE | UDT_POSITION | UDT_COLS);
    });

    job_list->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED, [this](wxDataViewEvent&) { on_list_select(); });

    btn_cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        int selected = job_list->GetSelectedRow();
        if (selected == wxNOT_FOUND) { return; }

        const JobState state = get_state(selected);
        if (state < ST_ERROR) {
            GUI::wxGetApp().printhost_job_queue().cancel(selected);
        }
    });

    btn_error->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        int selected = job_list->GetSelectedRow();
        if (selected == wxNOT_FOUND) { return; }
        GUI::show_error(nullptr, job_list->GetTextValue(selected, COL_ERRORMSG));
    });
}

void PrintHostQueueDialog::append_job(const PrintHostJob &job)
{
    wxCHECK_RET(!job.empty(), "PrintHostQueueDialog: Attempt to append an empty job");

    wxVector<wxVariant> fields;
    fields.push_back(wxVariant(wxString::Format("%d", job_list->GetItemCount() + 1)));
    fields.push_back(wxVariant(0));
    fields.push_back(wxVariant(_L("Queued")));
    fields.push_back(wxVariant(job.printhost->get_host()));
    boost::system::error_code ec;
    boost::uintmax_t size_i = boost::filesystem::file_size(job.upload_data.source_path, ec);
    std::stringstream stream;
    if (ec) {
        stream << "unknown";
        size_i = 0;
        BOOST_LOG_TRIVIAL(error) << ec.message();
    } else 
        stream << std::fixed << std::setprecision(2) << ((float)size_i / 1024 / 1024) << "MB";
    fields.push_back(wxVariant(stream.str()));
    fields.push_back(wxVariant(from_path(job.upload_data.upload_path)));
    fields.push_back(wxVariant(""));
    job_list->AppendItem(fields, static_cast<wxUIntPtr>(ST_NEW));
    // Both strings are UTF-8 encoded.
    upload_names.emplace_back(job.printhost->get_host(), job.upload_data.upload_path.string());

    wxGetApp().notification_manager()->push_upload_job_notification(job_list->GetItemCount(), (float)size_i / 1024 / 1024, job.upload_data.upload_path.string(), job.printhost->get_host());
}

void PrintHostQueueDialog::on_dpi_changed(const wxRect &suggested_rect)
{
    const int& em = em_unit();

    msw_buttons_rescale(this, em, { wxID_DELETE, wxID_CANCEL, btn_error->GetId() });

    SetMinSize(wxSize(HEIGHT * em, WIDTH * em));

    Fit();
    Refresh();

    save_user_data(UDT_SIZE | UDT_POSITION | UDT_COLS);
}

void PrintHostQueueDialog::on_sys_color_changed()
{
#ifdef _WIN32
    wxGetApp().UpdateDlgDarkUI(this);
    wxGetApp().UpdateDVCDarkUI(job_list);
#endif
}

PrintHostQueueDialog::JobState PrintHostQueueDialog::get_state(int idx)
{
    wxCHECK_MSG(idx >= 0 && idx < job_list->GetItemCount(), ST_ERROR, "Out of bounds access to job list");
    return static_cast<JobState>(job_list->GetItemData(job_list->RowToItem(idx)));
}

void PrintHostQueueDialog::set_state(int idx, JobState state)
{
    wxCHECK_RET(idx >= 0 && idx < job_list->GetItemCount(), "Out of bounds access to job list");
    job_list->SetItemData(job_list->RowToItem(idx), static_cast<wxUIntPtr>(state));

    switch (state) {
        case ST_NEW:        job_list->SetValue(_L("Queued"), idx, COL_STATUS); break;
        case ST_PROGRESS:   job_list->SetValue(_L("Uploading"), idx, COL_STATUS); break;
        case ST_ERROR:      job_list->SetValue(_L("Error"), idx, COL_STATUS); break;
        case ST_CANCELLING: job_list->SetValue(_L("Canceling"), idx, COL_STATUS); break;
        case ST_CANCELLED:  job_list->SetValue(_L("Canceled"), idx, COL_STATUS); break;
        case ST_COMPLETED:  job_list->SetValue(_L("Completed"), idx, COL_STATUS); break;
    }
    // This might be ambigous call, but user data needs to be saved time to time
    save_user_data(UDT_SIZE | UDT_POSITION | UDT_COLS);
}

void PrintHostQueueDialog::on_list_select()
{
    int selected = job_list->GetSelectedRow();
    if (selected != wxNOT_FOUND) {
        const JobState state = get_state(selected);
        btn_cancel->Enable(state < ST_ERROR);
        btn_error->Enable(state == ST_ERROR);
        Layout();
    } else {
        btn_cancel->Disable();
    }
}

void PrintHostQueueDialog::on_progress(Event &evt)
{
    wxCHECK_RET(evt.job_id < (size_t)job_list->GetItemCount(), "Out of bounds access to job list");

    if (evt.progress < 100) {
        set_state(evt.job_id, ST_PROGRESS);
        job_list->SetValue(wxVariant(evt.progress), evt.job_id, COL_PROGRESS);
    } else {
        set_state(evt.job_id, ST_COMPLETED);
        job_list->SetValue(wxVariant(100), evt.job_id, COL_PROGRESS);
    }

    on_list_select();

    if (evt.progress > 0)
    {
        wxVariant nm, hst;
        job_list->GetValue(nm, evt.job_id, COL_FILENAME);
        job_list->GetValue(hst, evt.job_id, COL_HOST);
        wxGetApp().notification_manager()->set_upload_job_notification_percentage(evt.job_id + 1, into_u8(nm.GetString()), into_u8(hst.GetString()), evt.progress / 100.f);
    }
}

void PrintHostQueueDialog::on_error(Event &evt)
{
    wxCHECK_RET(evt.job_id < (size_t)job_list->GetItemCount(), "Out of bounds access to job list");

    set_state(evt.job_id, ST_ERROR);

    auto errormsg = format_wxstr("%1%\n%2%", _L("Error uploading to print host") + ":", evt.status);
    job_list->SetValue(wxVariant(0), evt.job_id, COL_PROGRESS);
    job_list->SetValue(wxVariant(errormsg), evt.job_id, COL_ERRORMSG);    // Stashes the error message into a hidden column for later

    on_list_select();

    GUI::show_error(nullptr, errormsg);

    wxVariant nm, hst;
    job_list->GetValue(nm, evt.job_id, COL_FILENAME);
    job_list->GetValue(hst, evt.job_id, COL_HOST);
    wxGetApp().notification_manager()->upload_job_notification_show_error(evt.job_id + 1, into_u8(nm.GetString()), into_u8(hst.GetString()));
}

void PrintHostQueueDialog::on_cancel(Event &evt)
{
    wxCHECK_RET(evt.job_id < (size_t)job_list->GetItemCount(), "Out of bounds access to job list");

    set_state(evt.job_id, ST_CANCELLED);
    job_list->SetValue(wxVariant(0), evt.job_id, COL_PROGRESS);

    on_list_select();

    wxVariant nm, hst;
    job_list->GetValue(nm, evt.job_id, COL_FILENAME);
    job_list->GetValue(hst, evt.job_id, COL_HOST);
    wxGetApp().notification_manager()->upload_job_notification_show_canceled(evt.job_id + 1, into_u8(nm.GetString()), into_u8(hst.GetString()));
}

void PrintHostQueueDialog::on_info(Event& evt)
{
    /*
    wxCHECK_RET(evt.job_id < (size_t)job_list->GetItemCount(), "Out of bounds access to job list");
    
    if (evt.tag == L"resolve") {
        wxVariant hst(evt.status);
        job_list->SetValue(hst, evt.job_id, COL_HOST);
        wxGetApp().notification_manager()->set_upload_job_notification_host(evt.job_id + 1, into_u8(evt.status));
    } else if (evt.tag == L"complete") {
        wxVariant hst(evt.status);
        job_list->SetValue(hst, evt.job_id, COL_ERRORMSG);
        wxGetApp().notification_manager()->set_upload_job_notification_completed(evt.job_id + 1);
        wxGetApp().notification_manager()->set_upload_job_notification_status(evt.job_id + 1, into_u8(evt.status));
    } else if(evt.tag == L"complete_with_warning"){
        wxVariant hst(evt.status);
        job_list->SetValue(hst, evt.job_id, COL_ERRORMSG);
        wxGetApp().notification_manager()->set_upload_job_notification_completed_with_warning(evt.job_id + 1);
        wxGetApp().notification_manager()->set_upload_job_notification_status(evt.job_id + 1, into_u8(evt.status));
    } else if (evt.tag == L"set_complete_off") {
        wxGetApp().notification_manager()->set_upload_job_notification_comp_on_100(evt.job_id + 1, false);
    }
    */
}

void PrintHostQueueDialog::get_active_jobs(std::vector<std::pair<std::string, std::string>>& ret)
{
    int ic = job_list->GetItemCount();
    for (int i = 0; i < ic; i++)
    {
        auto item = job_list->RowToItem(i);
        auto data = job_list->GetItemData(item);
        JobState st = static_cast<JobState>(data);
        if(st == JobState::ST_NEW || st == JobState::ST_PROGRESS)
            ret.emplace_back(upload_names[i]);       
    }
}
void PrintHostQueueDialog::save_user_data(int udt)
{
    const auto em = GetTextExtent("m").x;
    auto *app_config = wxGetApp().app_config;
    if (udt & UserDataType::UDT_SIZE) {
        
        app_config->set("print_host_queue_dialog_height", std::to_string(this->GetSize().x / em));
        app_config->set("print_host_queue_dialog_width", std::to_string(this->GetSize().y / em));
    }
    if (udt & UserDataType::UDT_POSITION)
    {
        app_config->set("print_host_queue_dialog_x", std::to_string(this->GetPosition().x));
        app_config->set("print_host_queue_dialog_y", std::to_string(this->GetPosition().y));
    }
    if (udt & UserDataType::UDT_COLS)
    {
        for (size_t i = 0; i < job_list->GetColumnCount() - 1; i++)
        {
            app_config->set("print_host_queue_dialog_column_" + std::to_string(i), std::to_string(job_list->GetColumn(i)->GetWidth()));
        }
    }    
}
bool PrintHostQueueDialog::load_user_data(int udt, std::vector<int>& vector)
{
    auto* app_config = wxGetApp().app_config;
    auto hasget = [app_config](const std::string& name, std::vector<int>& vector)->bool {
        if (app_config->has(name)) {
            std::string val = app_config->get(name);
            if (!val.empty() || val[0]!='\0') {
                vector.push_back(std::stoi(val));
                return true;
            }
        }
        return false;
    };
    if (udt & UserDataType::UDT_SIZE) {
        if (!hasget("print_host_queue_dialog_height",vector))
            return false;
        if (!hasget("print_host_queue_dialog_width", vector))
            return false;
    }
    if (udt & UserDataType::UDT_POSITION)
    {
        if (!hasget("print_host_queue_dialog_x", vector))
            return false;
        if (!hasget("print_host_queue_dialog_y", vector))
            return false;
    }
    if (udt & UserDataType::UDT_COLS)
    {
        for (size_t i = 0; i < 7; i++)
        {
            if (!hasget("print_host_queue_dialog_column_" + std::to_string(i), vector))
                return false;
        }
    }
    return true;
}

ElegooPrintHostSendDialog::ElegooPrintHostSendDialog(const fs::path&            path,
                                                     PrintHostPostUploadActions post_actions,
                                                     const wxArrayString&       groups,
                                                     const wxArrayString&       storage_paths,
                                                     const wxArrayString&       storage_names,
                                                     bool                       switch_to_device_tab)
    : PrintHostSendDialog(path, post_actions, groups, storage_paths, storage_names, switch_to_device_tab)
    , m_timeLapse(0)
    , m_heatedBedLeveling(0)
    , m_BedType(BedType::btPTE)
{}

void ElegooPrintHostSendDialog::init() {

    auto preset_bundle = wxGetApp().preset_bundle;
    auto model_id = preset_bundle->printers.get_edited_preset().get_printer_type(preset_bundle);

    if (!(model_id == "Elegoo-CC" || model_id == "Elegoo-C")) {
        PrintHostSendDialog::init();
        return;
    }
           
    const auto& path = m_path;
    const auto& storage_paths = m_paths;
    const auto& post_actions  = m_post_actions;
    const auto& storage_names = m_storage_names;

    this->SetMinSize(wxSize(500, 300));
    const AppConfig* app_config = wxGetApp().app_config;

    std::string uploadAndPrint = app_config->get("recent", CONFIG_KEY_UPLOADANDPRINT);
    if (!uploadAndPrint.empty())
        post_upload_action = static_cast<PrintHostPostUploadAction>(std::stoi(uploadAndPrint));

    std::string timeLapse = app_config->get("recent", CONFIG_KEY_TIMELAPSE);
    if (!timeLapse.empty())
        m_timeLapse = std::stoi(timeLapse);
    std::string heatedBedLeveling = app_config->get("recent", CONFIG_KEY_HEATEDBEDLEVELING);
    if (!heatedBedLeveling.empty())
        m_heatedBedLeveling = std::stoi(heatedBedLeveling);
    std::string bedType = app_config->get("recent", CONFIG_KEY_BEDTYPE);
    if (!bedType.empty())
        m_BedType = static_cast<BedType>(std::stoi(bedType));

    // The target before the file name, as in the plain dialog: which of this model's printers the plate
    // goes to, and the filament mapping when the printer reports its slots.
    build_device_ui();

    auto* label_dir_hint = new wxStaticText(this, wxID_ANY, _L("Use forward slashes ( / ) as a directory separator if needed."));
    label_dir_hint->Wrap(CONTENT_WIDTH * wxGetApp().em_unit());

    wxSizerFlags flags = wxSizerFlags().Border(wxRIGHT, 16).Expand();

    content_sizer->Add(txt_filename, flags);
    content_sizer->AddSpacer(4);
    content_sizer->Add(label_dir_hint);
    content_sizer->AddSpacer(VERT_SPACING);

    if (combo_groups != nullptr) {
        // Repetier specific: Show a selection of file groups.
        auto* label_group = new wxStaticText(this, wxID_ANY, _L("Group"));
        content_sizer->Add(label_group);
        content_sizer->Add(combo_groups, 0, wxBOTTOM, 2 * VERT_SPACING);
        wxString recent_group = from_u8(app_config->get("recent", CONFIG_KEY_GROUP));
        if (!recent_group.empty())
            combo_groups->SetValue(recent_group);
    }

    if (combo_storage != nullptr) {
        // PrusaLink specific: User needs to choose a storage
        auto* label_group = new wxStaticText(this, wxID_ANY, _L("Upload to storage") + ":");
        content_sizer->Add(label_group);
        content_sizer->Add(combo_storage, 0, wxBOTTOM, 2 * VERT_SPACING);
        combo_storage->SetValue(storage_names.front());
        wxString recent_storage = from_u8(app_config->get("recent", CONFIG_KEY_STORAGE));
        if (!recent_storage.empty())
            combo_storage->SetValue(recent_storage);
    } else if (storage_names.GetCount() == 1) {
        // PrusaLink specific: Show which storage has been detected.
        auto* label_group = new wxStaticText(this, wxID_ANY, _L("Upload to storage") + ": " + storage_names.front());
        content_sizer->Add(label_group);
        m_preselected_storage = m_paths.front();
    }

    wxString recent_path = from_u8(app_config->get("recent", CONFIG_KEY_PATH));
    if (recent_path.Length() > 0 && recent_path[recent_path.Length() - 1] != '/') {
        recent_path += '/';
    }
    const auto recent_path_len = recent_path.Length();
    recent_path += path.filename().wstring();
    wxString   stem(path.stem().wstring());
    const auto stem_len = stem.Length();

    txt_filename->SetValue(recent_path);

    {
        auto checkbox_sizer = new wxBoxSizer(wxHORIZONTAL);
        auto checkbox       = new ::CheckBox(this, wxID_APPLY);
        checkbox->SetValue(m_switch_to_device_tab);
        checkbox->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) {
            m_switch_to_device_tab = e.IsChecked();
            e.Skip();
        });
        checkbox_sizer->Add(checkbox, 0, wxALL | wxALIGN_CENTER, FromDIP(2));

        auto checkbox_text = new wxStaticText(this, wxID_ANY, _L("Switch to Device tab after upload."), wxDefaultPosition, wxDefaultSize, 0);
        checkbox_sizer->Add(checkbox_text, 0, wxALL | wxALIGN_CENTER, FromDIP(2));
        checkbox_text->SetFont(::Label::Body_13);
        checkbox_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
        content_sizer->Add(checkbox_sizer);
        content_sizer->AddSpacer(VERT_SPACING);
    }
    warning_text = new wxStaticText(this, wxID_ANY,
                                    _L("The selected bed type does not match the file. Please confirm before starting the print."),
                                    wxDefaultPosition, wxDefaultSize, 0);
    uploadandprint_sizer = new wxBoxSizer(wxVERTICAL);
    {
        auto checkbox_sizer = new wxBoxSizer(wxHORIZONTAL);
        auto checkbox       = new ::CheckBox(this);
        checkbox->SetValue(post_upload_action == PrintHostPostUploadAction::StartPrint);
        checkbox->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) {
            if (e.IsChecked()) {
                post_upload_action = PrintHostPostUploadAction::StartPrint;
            } else {
                post_upload_action = PrintHostPostUploadAction::None;
            }
            refresh();
            e.Skip();
        });
        checkbox_sizer->Add(checkbox, 0, wxALL | wxALIGN_CENTER, FromDIP(2));

        auto checkbox_text = new wxStaticText(this, wxID_ANY, _L("Upload and Print"), wxDefaultPosition, wxDefaultSize, 0);
        checkbox_sizer->Add(checkbox_text, 0, wxALL | wxALIGN_CENTER, FromDIP(2));
        checkbox_text->SetFont(::Label::Body_13);
        checkbox_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
        content_sizer->Add(checkbox_sizer);
        content_sizer->AddSpacer(VERT_SPACING);
    }

    {
        auto checkbox_sizer = new wxBoxSizer(wxHORIZONTAL);
        auto checkbox       = new ::CheckBox(this);
        checkbox->SetValue(m_timeLapse == 1);
        checkbox->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) {
            m_timeLapse = e.IsChecked() ? 1 : 0;
            e.Skip();
        });
        checkbox_sizer->AddSpacer(16);
        checkbox_sizer->Add(checkbox, 0, wxALL | wxALIGN_CENTER, FromDIP(2));

        auto checkbox_text = new wxStaticText(this, wxID_ANY, _L("Time-lapse"), wxDefaultPosition, wxDefaultSize, 0);
        checkbox_sizer->Add(checkbox_text, 0, wxALL | wxALIGN_CENTER, FromDIP(2));
        checkbox_text->SetFont(::Label::Body_13);
        checkbox_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
        uploadandprint_sizer->Add(checkbox_sizer);
        uploadandprint_sizer->AddSpacer(VERT_SPACING);
    }

    {
        auto checkbox_sizer = new wxBoxSizer(wxHORIZONTAL);
        auto checkbox       = new ::CheckBox(this);
        checkbox->SetValue(m_heatedBedLeveling == 1);
        checkbox->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) {
            m_heatedBedLeveling = e.IsChecked() ? 1 : 0;
            e.Skip();
        });
        checkbox_sizer->AddSpacer(16);
        checkbox_sizer->Add(checkbox, 0, wxALL | wxALIGN_CENTER, FromDIP(2));

        auto checkbox_text = new wxStaticText(this, wxID_ANY, _L("Heated Bed Leveling"), wxDefaultPosition, wxDefaultSize, 0);
        checkbox_sizer->Add(checkbox_text, 0, wxALL | wxALIGN_CENTER, FromDIP(2));
        checkbox_text->SetFont(::Label::Body_13);
        checkbox_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
        uploadandprint_sizer->Add(checkbox_sizer);
        uploadandprint_sizer->AddSpacer(VERT_SPACING);
    }

    {
        auto radioBoxA = new ::RadioBox(this);
        auto radioBoxB = new ::RadioBox(this);
        if (m_BedType == BedType::btPC)
            radioBoxB->SetValue(true);
        else
            radioBoxA->SetValue(true);

        radioBoxA->Bind(wxEVT_LEFT_DOWN, [this, radioBoxA, radioBoxB](wxMouseEvent& e) {
            radioBoxA->SetValue(true);
            radioBoxB->SetValue(false);
            m_BedType = BedType::btPTE;
            refresh();
        });
        radioBoxB->Bind(wxEVT_LEFT_DOWN, [this, radioBoxA, radioBoxB](wxMouseEvent& e) {
            radioBoxA->SetValue(false);
            radioBoxB->SetValue(true);
            m_BedType = BedType::btPC;
            refresh();
        });

        {
            auto radio_sizer = new wxBoxSizer(wxHORIZONTAL);
            radio_sizer->AddSpacer(16);
            radio_sizer->Add(radioBoxA, 0, wxALL | wxALIGN_CENTER, FromDIP(2));

            auto checkbox_text = new wxStaticText(this, wxID_ANY, _L("Textured Build Plate (Side A)"), wxDefaultPosition, wxDefaultSize, 0);
            radio_sizer->Add(checkbox_text, 0, wxALL | wxALIGN_CENTER, FromDIP(2));
            checkbox_text->SetFont(::Label::Body_13);
            checkbox_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
            uploadandprint_sizer->Add(radio_sizer);
            uploadandprint_sizer->AddSpacer(VERT_SPACING);
        }
        {
            auto radio_sizer = new wxBoxSizer(wxHORIZONTAL);
            radio_sizer->AddSpacer(16);
            radio_sizer->Add(radioBoxB, 0, wxALL | wxALIGN_CENTER, FromDIP(2));

            auto checkbox_text = new wxStaticText(this, wxID_ANY, _L("Smooth Build Plate (Side B)"), wxDefaultPosition, wxDefaultSize, 0);
            radio_sizer->Add(checkbox_text, 0, wxALL | wxALIGN_CENTER, FromDIP(2));
            checkbox_text->SetFont(::Label::Body_13);
            checkbox_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
            uploadandprint_sizer->Add(radio_sizer);
            uploadandprint_sizer->AddSpacer(VERT_SPACING);
        }
    }
    {
        auto h_sizer = new wxBoxSizer(wxHORIZONTAL);
        warning_text->SetFont(::Label::Body_13);
        warning_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#FF1001")));
        // wrapping the text
        warning_text->Wrap(350);
        h_sizer->AddSpacer(16);
        h_sizer->Add(warning_text);

        uploadandprint_sizer->Add(h_sizer);
        uploadandprint_sizer->AddSpacer(VERT_SPACING);
    }

    content_sizer->Add(uploadandprint_sizer);
    uploadandprint_sizer->Show(post_upload_action == PrintHostPostUploadAction::StartPrint);
    warning_text->Show(post_upload_action == PrintHostPostUploadAction::StartPrint && appBedType() != m_BedType);

    uploadandprint_sizer->Layout();

    if (size_t extension_start = recent_path.find_last_of('.'); extension_start != std::string::npos)
        m_valid_suffix = recent_path.substr(extension_start);
    // .gcode suffix control
    auto validate_path = [this](const wxString& path) -> bool {
        if (!path.Lower().EndsWith(m_valid_suffix.Lower())) {
            MessageDialog msg_wingow(this,
                                     wxString::Format(_L("Upload filename doesn't end with \"%s\". Do you wish to continue?"),
                                                      m_valid_suffix),
                                     wxString(SLIC3R_APP_NAME), wxYES | wxNO);
            if (msg_wingow.ShowModal() == wxID_NO)
                return false;
        }
        return true;
    };

    auto* btn_ok = add_button(wxID_OK, true, _L("Upload"));
    btn_ok->Bind(wxEVT_BUTTON, [this, validate_path](wxCommandEvent&) {
        if (validate_path(txt_filename->GetValue())) {
            // post_upload_action = PrintHostPostUploadAction::None;
            // A CANVAS tray of another material than the filament: ask before starting.
            if (post_upload_action == PrintHostPostUploadAction::StartPrint && !confirm_qidi_start())
                return;
            EndDialog(wxID_OK);
        }
    });
    txt_filename->SetFocus();

    add_work_list_button(validate_path);
    add_button(wxID_CANCEL, false, _L("Cancel"));
    if (m_probe_pending)
        set_send_enabled(false);
    finalize();

#ifdef __linux__
    // On Linux with GTK2 when text control lose the focus then selection (colored background) disappears but text color stay white
    // and as a result the text is invisible with light mode
    // see https://github.com/prusa3d/PrusaSlicer/issues/4532
    // Workaround: Unselect text selection explicitly on kill focus
    txt_filename->Bind(
        wxEVT_KILL_FOCUS,
        [this](wxEvent& e) {
            e.Skip();
            txt_filename->SetInsertionPoint(txt_filename->GetLastPosition());
        },
        txt_filename->GetId());
#endif /* __linux__ */

    Bind(wxEVT_SHOW, [=](const wxShowEvent&) {
        // Another similar case where the function only works with EVT_SHOW + CallAfter,
        // this time on Mac.
        CallAfter([=]() {
            txt_filename->SetInsertionPoint(0);
            txt_filename->SetSelection(recent_path_len, recent_path_len + stem_len);
        });
    });
}

void ElegooPrintHostSendDialog::EndModal(int ret)
{
    if (ret == wxID_OK) {
        if (!confirm_slot_map_still_valid())
            return; // the dialog stays open on the re-read trays

        AppConfig* app_config = wxGetApp().app_config;
        app_config->set("recent", CONFIG_KEY_UPLOADANDPRINT, std::to_string(static_cast<int>(post_upload_action)));
        app_config->set("recent", CONFIG_KEY_TIMELAPSE, std::to_string(m_timeLapse));
        app_config->set("recent", CONFIG_KEY_HEATEDBEDLEVELING, std::to_string(m_heatedBedLeveling));
        app_config->set("recent", CONFIG_KEY_BEDTYPE, std::to_string(static_cast<int>(m_BedType)));
        // The auto-refill choice, for this printer only (owner D7: remembered per printer).
        if (m_auto_refill && m_auto_refill->IsShown() && !m_auto_refill_key.empty())
            app_config->set(CONFIG_SECTION_AUTO_REFILL, m_auto_refill_key, m_auto_refill->GetValue() ? "1" : "0");
    }

    PrintHostSendDialog::EndModal(ret);
}

bool ElegooPrintHostSendDialog::picked_is_cc2() const
{
    if (m_device_sel >= 0 && m_device_sel < (int) m_devices.size() && ElegooCc2::is_cc2_model(m_devices[m_device_sel].printer_model))
        return true;
    return ElegooCc2::is_cc2_model(m_printer_model) || ElegooCc2::is_cc2_model(m_model_key);
}

// The CANVAS auto-refill: when a tray runs out mid-print, the printer goes on from another tray with
// the same filament. ElegooSlicer sets it (method 2004) before every start on a printer with a CANVAS;
// here it is a checkbox, shown only when the picked Centauri Carbon 2 reported a connected CANVAS.
void ElegooPrintHostSendDialog::rebuild_vendor_options()
{
    if (!m_vendor_panel || !m_vendor_sizer)
        return;
    m_vendor_sizer->Clear(true);
    m_auto_refill = nullptr;
    m_auto_refill_key.clear();
    if (!m_device_status.canvas || !picked_is_cc2()) {
        m_vendor_panel->Hide();
        return;
    }
    std::string device_id, address;
    if (m_device_sel >= 0 && m_device_sel < (int) m_devices.size()) {
        device_id = m_devices[m_device_sel].id;
        address   = m_devices[m_device_sel].address;
    }
    m_auto_refill_key = ElegooCc2::auto_refill_memory_key(device_id, address);
    const AppConfig*  app_config = wxGetApp().app_config;
    const std::string remembered = (app_config && !m_auto_refill_key.empty()) ?
                                       app_config->get(CONFIG_SECTION_AUTO_REFILL, m_auto_refill_key) : std::string();
    m_auto_refill = new wxCheckBox(m_vendor_panel, wxID_ANY, _L("CANVAS auto-refill"));
    m_auto_refill->SetValue(ElegooCc2::auto_refill_initial(remembered, m_device_status.canvas_auto_refill));
    m_auto_refill->SetToolTip(_L("When a CANVAS tray runs out during the print, continue from another tray with the same "
                                 "filament. Set on the printer just before the print starts; remembered for this printer."));
    m_vendor_sizer->Add(m_auto_refill, 0, wxBOTTOM, FromDIP(4));
    m_vendor_panel->Show(true);
    m_vendor_panel->Layout();
}

std::vector<ElegooCanvasMapping::UsedFilament> ElegooPrintHostSendDialog::used_filaments() const
{
    std::vector<ElegooCanvasMapping::UsedFilament> out;
    for (int index : m_mapping_filament) {
        ElegooCanvasMapping::UsedFilament u;
        u.index = index;
        if (const SendPlateFilament* f = plate_filament(index)) {
            u.type        = f->type;
            u.colour      = f->colour;
            u.alias       = f->alias;
            u.nozzle_temp = f->nozzle_temp;
        }
        out.push_back(std::move(u));
    }
    return out;
}

std::vector<ElegooStartPrint::SlotMapEntry> ElegooPrintHostSendDialog::slot_map() const
{
    if (!m_device_status.canvas)
        return {};
    return ElegooCanvasMapping::slot_map_for(used_filaments(), mapping_choice_positions(), m_device_status.slots,
                                             ElegooStartPrint::AS_SLICED_IDENTITY_MAP);
}

std::map<std::string, std::string> ElegooPrintHostSendDialog::extendedInfo() const
{
    std::map<std::string, std::string> info{{"bedType", std::to_string(static_cast<int>(m_BedType))},
                                            {"timeLapse", std::to_string(m_timeLapse)},
                                            {"heatedBedLeveling", std::to_string(m_heatedBedLeveling)}};
    // Only when the dialog read a CANVAS: without one the start command keeps its old shape exactly.
    if (m_device_status.canvas) {
        info["canvasAttached"] = "1";
        info["slotMap"]        = ElegooStartPrint::format_slot_map(slot_map());
        // The Centauri Carbon 2's auto-refill (ElegooCc2::start_print_over sends 2004 with it).
        if (m_auto_refill)
            info["canvasAutoRefill"] = m_auto_refill->GetValue() ? "1" : "0";
    }
    return info;
}

int ElegooPrintHostSendDialog::preselect_slot(const SendPlateFilament& f) const
{
    if (!m_device_status.canvas)
        return -1;
    if (!m_memory_loaded) {
        m_memory        = ElegooCanvasMapping::load();
        m_memory_loaded = true;
    }
    ElegooCanvasMapping::UsedFilament u;
    u.index  = f.index;
    u.type   = f.type;
    u.colour = f.colour;
    u.alias  = f.alias;
    return ElegooCanvasMapping::recall(m_memory, u, m_device_status.slots);
}

wxString ElegooPrintHostSendDialog::mapping_warning() const
{
    if (!m_device_status.canvas)
        return PrintHostSendDialog::mapping_warning();
    const auto used     = used_filaments();
    const auto warnings = ElegooCanvasMapping::warnings_for(used, mapping_choice_positions(), m_device_status.slots);
    wxString   text;
    auto       add = [&text](const wxString& line) {
        if (!text.IsEmpty())
            text += "\n";
        text += line;
    };
    // The msgids are the ones the wxChoice rows used, so existing translations still apply; the
    // tray is named by its tile label ("1B") rather than the old flat number.
    auto slot_lbl = [this](int protocol_index) { return third_party_slot_tile_label(m_device_status, protocol_index); };
    for (const ElegooCanvasMapping::Warning& w : warnings) {
        switch (w.kind) {
        case ElegooCanvasMapping::WarningKind::MoreFilamentsThanTrays:
            add(_L("This plate uses more filaments than the CANVAS has loaded trays."));
            break;
        case ElegooCanvasMapping::WarningKind::SharedTray:
            add(format_wxstr(_L("Filament %1% prints from the same tray as another filament."), w.filament + 1));
            break;
        case ElegooCanvasMapping::WarningKind::TemperatureOutOfRange:
            add(format_wxstr(_L("Filament %1%: its nozzle temperature is outside the range of tray %2%."), w.filament + 1, slot_lbl(w.slot)));
            break;
        case ElegooCanvasMapping::WarningKind::EmptyTray:
            add(format_wxstr(_L("Filament %1% is mapped to tray %2%, which is empty."), w.filament + 1, slot_lbl(w.slot)));
            break;
        }
    }
    return text;
}

bool ElegooPrintHostSendDialog::confirm_slot_map_still_valid()
{
    if (post_upload_action != PrintHostPostUploadAction::StartPrint || !m_device_status.canvas)
        return true;
    const auto entries = slot_map();
    // What goes out, in the log, so the owner's test print can settle what "As sliced" should be
    // (design D4): an empty slot_map means the printer decides.
    BOOST_LOG_TRIVIAL(info) << "CANVAS: slot_map for this print: ["
                            << ElegooStartPrint::format_slot_map(entries) << "]"
                            << (entries.empty() ? " (every filament as sliced: an empty slot_map is sent)" : "");
    if (!entries.empty() && m_device_sel >= 0 && m_device_sel < (int) m_devices.size()) {
        PrintHostDevices::Device d = m_devices[m_device_sel];
        if (d.printer_model.empty())
            d.printer_model = m_model_key;
        PrintHostDevices::Status fresh;
        {
            wxBusyCursor wait;
            fresh = PrintHostDevices::probe(d, 3);
        }
        if (fresh.canvas) {
            const std::string why = ElegooCanvasMapping::validate(entries, fresh.slots);
            if (!why.empty()) {
                BOOST_LOG_TRIVIAL(warning) << "CANVAS: not sending, " << why;
                show_error(this, _L("A CANVAS tray chosen for this print has changed since this dialog read the printer. "
                                    "The trays have been read again; check the mapping and press Upload again."));
                refresh_device_status();
                return false;
            }
        } else {
            // A second read that fails changes nothing: the start command itself will reach the
            // printer or say why not.
            BOOST_LOG_TRIVIAL(info) << "CANVAS: could not re-read the trays before sending (" << fresh.error << "); sending the mapping as chosen";
        }
    }
    try {
        if (!m_memory_loaded) {
            m_memory        = ElegooCanvasMapping::load();
            m_memory_loaded = true;
        }
        ElegooCanvasMapping::remember(m_memory, used_filaments(), mapping_choice_positions(), m_device_status.slots);
        ElegooCanvasMapping::save(m_memory);
    } catch (...) {}
    return true;
}

BedType ElegooPrintHostSendDialog::appBedType() const
{
    std::string str_bed_type = wxGetApp().app_config->get("curr_bed_type");
    int bed_type_value = atoi(str_bed_type.c_str());
    return static_cast<BedType>(bed_type_value);
}

void ElegooPrintHostSendDialog::refresh()
{
    if (uploadandprint_sizer) {
        if (post_upload_action == PrintHostPostUploadAction::StartPrint) {
            uploadandprint_sizer->Show(true);
        } else {
            uploadandprint_sizer->Show(false);
        }
    }
    if (warning_text) {
        warning_text->Show(post_upload_action == PrintHostPostUploadAction::StartPrint && appBedType() != m_BedType);
    }
    this->Layout();
    this->Fit();
}

}}
