// #include "libslic3r/GCodeSender.hpp"
//#include "slic3r/Utils/Serial.hpp"
#include "Tab.hpp"
#include "CustomViewDialog.hpp"
#include "SettingsPageStrip.hpp"
#include "SettingsViewSelector.hpp"
#include "BambuSetupNoticeDialog.hpp"
#include "MixedSublayerUi.hpp"
#include "PresetHints.hpp"
#include "libslic3r/LifecycleFire.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/WipeTowerInterface.hpp"
#include "WipeTowerDialog.hpp"
#include "SmallAreaInfillFlowCompensationDialog.hpp"

#include "Search.hpp"
#include "OG_CustomCtrl.hpp"

#include <array>

#include <wx/app.h>
#include <wx/button.h>
#include <wx/panel.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>

#include <wx/bmpcbox.h>
#include <wx/bmpbuttn.h>
#include <wx/treectrl.h>
#include <wx/imaglist.h>
#include <wx/settings.h>
#include <wx/filedlg.h>
#include <algorithm>
#include <cstdint>
#include <set>
#include <iomanip>
#include <sstream>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/join.hpp>
#include <boost/algorithm/string/replace.hpp>
#include "libslic3r/libslic3r.h"
#include "slic3r/GUI/OptionsGroup.hpp"
#include "wxExtensions.hpp"
#include "PresetComboBoxes.hpp"
#include "FilamentColorUtils.hpp"
#include "libslic3r/Showcase/MultiColourFilament.hpp"
#include "FavoriteFilamentsUI.hpp"
#include <wx/wupdlock.h>

#include "GUI_App.hpp"
#include "GUI_ObjectList.hpp"
#include "Plater.hpp"
#include "ParamsDialog.hpp"
#include "libslic3r/PlateBedTypes.hpp"
#include "MainFrame.hpp"
#include "format.hpp"
#include "UnsavedChangesDialog.hpp"
#include "SavePresetDialog.hpp"
#include "EditGCodeDialog.hpp"
#include "GcodeSyncDialog.hpp"
#include "MsgDialog.hpp"
#include "Notebook.hpp"
#ifdef EDGE_PYTHON_PLUGINS
#include "PluginWarnings.hpp"
#include "slic3r/plugin/PluginConfig.hpp"
#endif

#include "Widgets/Label.hpp"
#include "Widgets/TabCtrl.hpp"
#include "Widgets/TabWrap.hpp"
#include "SettingsPageIcons.hpp"
#include "MarkdownTip.hpp"
#include "Search.hpp"
#include "BedShapeDialog.hpp"
#include "libslic3r/GCode/Thumbnails.hpp"
#include "NotificationManager.hpp"

#include "BedShapeDialog.hpp"
// #include "BonjourDialog.hpp"
// Ultra (support sets): the Support-set row on the Support page.
#include "libslic3r/SupportSet.hpp"
#include "libslic3r/SidebarLayout.hpp"
// "Use Bambu defaults" on the Prime tower group.
#include "libslic3r/PrimeTowerDefaults.hpp"
#include "libslic3r/FineDetail.hpp"
#include "libslic3r/ResinWells.hpp"
// The row's label, also its handle: a widget-only row has no option key for get_line() (TabPrint::tower_defaults_line).
static const char* const TOWER_DEFAULTS_ROW_LABEL = L("Bambu defaults");
#include "GUI_Factories.hpp"
#include "SupportGroupsDialog.hpp"
#include "SupportSetEditDialog.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/SegmentedToggle.hpp"
#include "Widgets/NozzleStrip.hpp"
#include "ExtruderSettingsDialog.hpp"
#include "libslic3r/NozzleStripModel.hpp"
#include "FlowVariantEdit.hpp"
#include "ExtruderSync.hpp"
#include "FlowTableField.hpp"
#include "MaxFlowResultDialog.hpp"
#include "libslic3r/MaxFlowTest.hpp"
#include "libslic3r/NozzleProcess.hpp"
#include "libslic3r/NozzleOverride.hpp"
#include "libslic3r/ToolSlots.hpp"
#include "FilamentNozzleValuesDialog.hpp"
#include "CostsDialog.hpp"
#include "StartupSoundDialog.hpp"
#include "libslic3r/GCode/BedLevelingTool.hpp"
#include "libslic3r/GCode/RequiredPlaceholders.hpp"
#include "libslic3r/GCode/StartupSound.hpp"
#include "libslic3r/PresetFlowVariant.hpp"
#include "FlowTypeHelper.hpp"
#include <wx/textdlg.h>
#ifdef WIN32
	#include <commctrl.h>
#endif // WIN32

namespace Slic3r {
namespace GUI {

#define DISABLE_UNDO_SYS

// Forward declaration for early use; definitions live later in this translation unit.
static void validate_custom_gcode_cb(Tab* tab, const wxString& title, const t_config_option_key& opt_key, const boost::any& value);

static const std::vector<std::string> plate_keys = { "curr_bed_type", "skirt_start_angle", "first_layer_print_sequence", "first_layer_sequence_choice", "other_layers_print_sequence", "other_layers_sequence_choice", "print_sequence", "spiral_mode"};

static std::string bed_type_to_rule_key(BedType bed_type)
{
    switch (bed_type) {
    case btPEI:  return "btPEI";
    case btGESP: return "btGESP";
    default:     return "";
    }
}

static std::string nozzle_diameter_to_rule_key(double nozzle_diameter)
{
    std::ostringstream ss;
    ss << std::fixed << std::setprecision(2) << nozzle_diameter;
    std::string out = ss.str();
    while (!out.empty() && out.back() == '0')
        out.pop_back();
    if (!out.empty() && out.back() == '.')
        out.pop_back();
    return out + "mm";
}

static void validate_filament_hot_bed_nozzle_relation(wxWindow* parent)
{
    (void)parent;
    auto& app = wxGetApp();
    if (!app.has_filament_hot_bed_nozzle_rules() || app.preset_bundle == nullptr)
        return;

    const Preset& filament_preset = app.preset_bundle->filaments.get_edited_preset();
    std::string filament_type;
    if (auto filament_type_opt = filament_preset.config.option<ConfigOptionStrings>("filament_type");
        filament_type_opt != nullptr && !filament_type_opt->values.empty())
    {
        filament_type = filament_type_opt->values.front();
    }
    if (filament_type.empty())
        return;

    auto&       printer_preset = app.preset_bundle->printers.get_edited_preset();
    const auto& printer_config = printer_preset.config;
    BedType     bed_type = printer_preset.get_default_bed_type(app.preset_bundle);
    if (app.preset_bundle->project_config.has("curr_bed_type"))
        bed_type = app.preset_bundle->project_config.opt_enum<BedType>("curr_bed_type");
    const std::string bed_key = bed_type_to_rule_key(bed_type);

    if (!bed_key.empty()) {        
        const bool is_supported = app.is_bed_filament_supported(bed_key, filament_type);
        const bool is_warning   = app.is_bed_filament_warning(bed_key, filament_type);
        (void)is_supported;
        (void)is_warning;
    }

    const auto* nozzle_opt = printer_config.option<ConfigOptionFloats>("nozzle_diameter");
    if (nozzle_opt != nullptr && !nozzle_opt->values.empty()) {
        const std::string nozzle_key = nozzle_diameter_to_rule_key(nozzle_opt->values.front());
        NozzleType        nozzle_mat = NozzleType::ntUndefine;
        if (const auto* nto = printer_config.option<ConfigOptionEnum<NozzleType>>("nozzle_type"))
            nozzle_mat = nto->value;
        const bool is_noz_warn = app.is_nozzle_filament_warning(nozzle_key, filament_preset.name, nozzle_mat);
        (void)is_noz_warn;
    }
}

void Tab::Highlighter::set_timer_owner(wxEvtHandler* owner, int timerid/* = wxID_ANY*/)
{
    m_timer.SetOwner(owner, timerid);
}

void Tab::Highlighter::init(std::pair<OG_CustomCtrl*, bool*> params)
{
    if (m_timer.IsRunning())
        invalidate();
    if (!params.first || !params.second)
        return;

    m_timer.Start(300, false);

    m_custom_ctrl = params.first;
    m_show_blink_ptr = params.second;

    *m_show_blink_ptr = true;
    m_custom_ctrl->Refresh();
}

void Tab::Highlighter::invalidate()
{
    m_timer.Stop();

    if (m_custom_ctrl && m_show_blink_ptr) {
        *m_show_blink_ptr = false;
        m_custom_ctrl->Refresh();
        m_show_blink_ptr = nullptr;
        m_custom_ctrl = nullptr;
    }

    m_blink_counter = 0;
}

void Tab::Highlighter::blink()
{
    if (m_custom_ctrl && m_show_blink_ptr) {
        *m_show_blink_ptr = !*m_show_blink_ptr;
        m_custom_ctrl->Refresh();
    }
    else
        return;

    if ((++m_blink_counter) == 11)
        invalidate();
}

//BBS: GUI refactor
Tab::Tab(ParamsPanel* parent, const wxString& title, Preset::Type type) :
    m_parent(parent), m_title(title), m_type(type)
{
    Create(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL/*, name*/);
    this->SetFont(Slic3r::GUI::wxGetApp().normal_font());

    wxGetApp().UpdateDarkUI(this);
    SetBackgroundColour(*wxWHITE);

    m_compatible_printers.type			= Preset::TYPE_PRINTER;
    m_compatible_printers.key_list		= "compatible_printers";
    m_compatible_printers.key_condition	= "compatible_printers_condition";
    //m_compatible_printers.dialog_title  = _L("Compatible printers");
    //m_compatible_printers.dialog_label  = _L("Select the printers this profile is compatible with.");

    m_compatible_prints.type			= Preset::TYPE_PRINT;
    m_compatible_prints.key_list 		= "compatible_prints";
    m_compatible_prints.key_condition	= "compatible_prints_condition";
    //m_compatible_prints.dialog_title 	= _L("Compatible print profiles");
    //m_compatible_prints.dialog_label 	= _L("Select the print profiles this profile is compatible with.");

    wxGetApp().tabs_list.push_back(this);

    m_em_unit = em_unit(m_parent); //wxGetApp().em_unit();

    m_config_manipulation = get_config_manipulation();

    Bind(wxEVT_SIZE, ([](wxSizeEvent &evt) {
        //for (auto page : m_pages)
        //    if (! page.get()->IsShown())
        //        page->layout_valid = false;
        evt.Skip();
    }));

    m_highlighter.set_timer_owner(this, 0);
    this->Bind(wxEVT_TIMER, [this](wxTimerEvent&)
    {
        m_highlighter.blink();
    });
}

void Tab::set_type()
{
    if (m_name == PRESET_PRINT_NAME)              { m_type = Slic3r::Preset::TYPE_PRINT; }
    else if (m_name == "sla_print")     { m_type = Slic3r::Preset::TYPE_SLA_PRINT; }
    else if (m_name == PRESET_FILAMENT_NAME)      { m_type = Slic3r::Preset::TYPE_FILAMENT; }
    else if (m_name == "sla_material")  { m_type = Slic3r::Preset::TYPE_SLA_MATERIAL; }
    else if (m_name == PRESET_PRINTER_NAME)       { m_type = Slic3r::Preset::TYPE_PRINTER; }
    else                                { m_type = Slic3r::Preset::TYPE_INVALID; assert(false); }
}

// sub new
//BBS: GUI refactor, change tab to fit into ParamsPanel
void Tab::create_preset_tab()
{
//move to ParamsPanel
/*#ifdef __WINDOWS__
    SetDoubleBuffered(true);
#endif //__WINDOWS__*/
    auto panel = this;

    m_preset_bundle = wxGetApp().preset_bundle;

    // Vertical sizer to hold the choice menu and the rest of the page.
/*#ifdef __WXOSX__
    auto  *main_sizer = new wxBoxSizer(wxVERTICAL);
    main_sizer->SetSizeHints(this);
    this->SetSizer(main_sizer);

    // Create additional panel to Fit() it from OnActivate()
    // It's needed for tooltip showing on OSX
    m_tmp_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL);
    auto panel = m_tmp_panel;
    auto  sizer = new wxBoxSizer(wxVERTICAL);
    m_tmp_panel->SetSizer(sizer);
    m_tmp_panel->Layout();

    main_sizer->Add(m_tmp_panel, 1, wxEXPAND | wxALL, 0);
#else
    Tab *panel = this;
    auto  *sizer = new wxBoxSizer(wxVERTICAL);
    sizer->SetSizeHints(panel);
    panel->SetSizer(sizer);
#endif //__WXOSX__*/

    // BBS: model config
    if (m_type < Preset::TYPE_COUNT) {
        // preset chooser
        m_presets_choice = new TabPresetComboBox(panel, m_type);
        // m_presets_choice->SetFont(Label::Body_10); // BBS
        m_presets_choice->set_selection_changed_function([this](int selection) {
            if (!m_presets_choice->selection_is_changed_according_to_physical_printers())
            {
                if (m_type == Preset::TYPE_PRINTER && !m_presets_choice->is_selected_physical_printer())
                    m_preset_bundle->physical_printers.unselect_printer();

                // select preset
                std::string preset_name = m_presets_choice->GetString(selection).ToUTF8().data();
                select_preset(Preset::remove_suffix_modified(preset_name));
            }
        });
    }

    auto color = wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOW);

    //buttons
    m_scaled_buttons.reserve(6);
    m_scaled_bitmaps.reserve(4);

    m_top_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize);
    // BBS: open this tab by select first
    m_top_panel->SetBackgroundColour(*wxWHITE);
    m_top_panel->Bind(wxEVT_LEFT_UP, [this](auto & e) {
        restore_last_select_item();
    });

    //add_scaled_button(panel, &m_btn_compare_preset, "compare");
    add_scaled_button(m_top_panel, &m_btn_save_preset, "save");
    add_scaled_button(m_top_panel, &m_btn_delete_preset, "cross");
    if (m_type == Preset::TYPE_PRINTER || m_type == Preset::TYPE_PRINT || m_type == Preset::TYPE_FILAMENT) {
        add_scaled_button(m_top_panel, &m_btn_extruder_sync, "copy_menu");
        m_btn_extruder_sync->SetToolTip(_L("Copy differing values to the other extruders or nozzle variants"));
        m_btn_extruder_sync->Hide();
        m_btn_extruder_sync->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { sync_extruder_params(); });
    }
    if (FavoritePresets::Kind favorite_kind; FavoriteFilamentsUI::kind_of(m_type, favorite_kind)) {
        // Favourite filaments / process presets: the star toggles the selected preset; the combo's
        // context menu (right-click, context-menu key, Shift+F10) and the stars in its list do the same.
        add_scaled_button(m_top_panel, &m_btn_favorite, into_u8(FavoriteFilamentsUI::star_icon_name(false)));
        m_btn_favorite->Bind(wxEVT_BUTTON, [this, favorite_kind](wxCommandEvent &) {
            FavoriteFilamentsUI::toggle(FavoriteFilamentsUI::key_for(m_presets->get_selected_preset()), favorite_kind);
            update_favorite_button();
        });
        m_favorite_subscription = FavoriteFilamentsUI::subscribe([this]() { update_favorite_button(); }, favorite_kind);
    }
    //if (m_type == Preset::Type::TYPE_PRINTER)
    //    add_scaled_button(panel, &m_btn_edit_ph_printer, "cog");

    m_show_incompatible_presets = false;
    add_scaled_bitmap(this, m_bmp_show_incompatible_presets, "flag_red");
    add_scaled_bitmap(this, m_bmp_hide_incompatible_presets, "flag_green");

    //add_scaled_button(panel, &m_btn_hide_incompatible_presets, m_bmp_hide_incompatible_presets.name());

    //m_btn_compare_preset->SetToolTip(_L("Compare presets"));
    // TRN "Save current Settings"
    m_btn_save_preset->SetToolTip(wxString::Format(_L("Save current %s"), m_title));
    m_btn_delete_preset->SetToolTip(_(L("Delete this preset")));
    m_btn_delete_preset->Hide();

    /*add_scaled_button(panel, &m_question_btn, "question");
    m_question_btn->SetToolTip(_(L("Hover the cursor over buttons to find more information \n"
                                   "or click this button.")));

    add_scaled_button(panel, &m_search_btn, "search");
    m_search_btn->SetToolTip(format_wxstr(_L("Search in settings [%1%]"), _L("Ctrl+") + "F"));*/

    // Bitmaps to be shown on the "Revert to system" aka "Lock to system" button next to each input field.
    add_scaled_bitmap(this, m_bmp_value_lock  , "unlock_normal");
    add_scaled_bitmap(this, m_bmp_value_unlock, "lock_normal");
    m_bmp_non_system = &m_bmp_white_bullet;
    // Bitmaps to be shown on the "Undo user changes" button next to each input field.
    add_scaled_bitmap(this, m_bmp_value_revert, "undo");
    add_scaled_bitmap(this, m_bmp_white_bullet, "dot");
    // Bitmap to be shown on the "edit" button before to each editable input field.
    add_scaled_bitmap(this, m_bmp_edit_value, "edit");

    set_tooltips_text();

    add_scaled_button(m_top_panel, &m_undo_btn,        m_bmp_white_bullet.name());
    //add_scaled_button(m_top_panel, &m_undo_to_sys_btn, m_bmp_white_bullet.name());
    add_scaled_button(m_top_panel, &m_btn_search,      "search");
    m_btn_search->SetToolTip(_L("Search in preset"));

    //search input
    m_search_item = new StaticBox(m_top_panel);
    StateColor box_colour(std::pair<wxColour, int>(*wxWHITE, StateColor::Normal));
    StateColor box_border_colour(std::pair<wxColour, int>(wxColour("#009688"), StateColor::Normal)); // ORCA match border color with other input/combo boxes

    m_search_item->SetBackgroundColor(box_colour);
    m_search_item->SetBorderColor(box_border_colour);
    m_search_item->SetCornerRadius(5);


    //StateColor::darkModeColorFor(wxColour(238, 238, 238)), wxDefaultPosition, wxSize(m_top_panel->GetSize().GetWidth(), 3 * wxGetApp().em_unit()), 8);
    auto search_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_search_input = new TextInput(m_search_item, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxDefaultSize, 0 | wxBORDER_NONE);
    m_search_input->SetName("Search in preset"); // what the automation lists it as
    m_search_input->SetBackgroundColour(wxColour(238, 238, 238));
    m_search_input->SetForegroundColour(wxColour(43, 52, 54));
    m_search_input->SetFont(wxGetApp().bold_font());
    m_search_input->SetIcon(*BitmapCache().load_svg("search", FromDIP(16), FromDIP(16)));
    m_search_input->GetTextCtrl()->SetHint(_L("Search in preset") + dots);
    search_sizer->Add(new wxWindow(m_search_item, wxID_ANY, wxDefaultPosition, wxSize(0, 0)), 0, wxEXPAND|wxLEFT|wxRIGHT, FromDIP(2));
    search_sizer->Add(m_search_input, 1, wxEXPAND | wxALL, FromDIP(2));
    //bbl for linux
    //search_sizer->Add(new wxWindow(m_search_input, wxID_ANY, wxDefaultPosition, wxSize(0, 0)), 0, wxEXPAND | wxLEFT, 16);


     m_search_item->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &e) {
        m_search_input->SetFocus();
    });

    m_search_input->Bind(wxCUSTOMEVT_EXIT_SEARCH, [this](wxCommandEvent &) {
         Freeze();
        if (m_presets_choice) m_presets_choice->Show();

        m_btn_save_preset->Show();
        if (m_btn_favorite)
            m_btn_favorite->Show();
        m_undo_btn->Show();          // ORCA: fixes revert preset button visible while search box focused
        m_btn_search->Show();
        m_search_item->Hide();
        // Orca #18357: show the delete button only when the preset can be deleted (not for system presets)
        m_searching = false;
        update_btns_enabling();
        update_extruder_sync_button();

        m_search_item->Refresh();
        m_search_item->Update();
        m_search_item->Layout();

        this->GetParent()->Refresh();
        this->GetParent()->Update();
        this->GetParent()->Layout();
        Thaw();
    });

    m_search_item->SetSizer(search_sizer);
    m_search_item->Layout();
    search_sizer->Fit(m_search_item);

    m_search_item->Hide();
    //m_btn_search->SetId(wxID_FIND_PROCESS);

    m_btn_search->Bind(
        wxEVT_BUTTON,
        [this](wxCommandEvent &) {
         Freeze();
         if (m_presets_choice)
             m_presets_choice->Hide();

         m_btn_save_preset->Hide();
         if (m_btn_extruder_sync)
             m_btn_extruder_sync->Hide();
         m_btn_delete_preset->Hide(); // ORCA: fixes delete preset button visible while search box focused
         if (m_btn_favorite)
             m_btn_favorite->Hide();
         m_undo_btn->Hide();          // ORCA: fixes revert preset button visible while search box focused
         m_btn_search->Hide();
         m_search_item->Show();
         m_searching = true;

         this->GetParent()->Refresh();
         this->GetParent()->Update();
         this->GetParent()->Layout();

         wxGetApp().plater()->search(false, m_type, m_top_panel->GetParent(), m_search_input, m_btn_search);
         Thaw();

        });

    m_undo_btn->Bind(wxEVT_BUTTON, ([this](wxCommandEvent) { on_roll_back_value(); }));
    //m_undo_to_sys_btn->Bind(wxEVT_BUTTON, ([this](wxCommandEvent) { on_roll_back_value(true); }));
    /* m_search_btn->Bind(wxEVT_BUTTON, [](wxCommandEvent) { wxGetApp().plater()->search(false); });*/

    // Colors for ui "decoration"
    m_sys_label_clr			= wxGetApp().get_label_clr_sys();
    m_modified_label_clr	= wxGetApp().get_label_clr_modified();
    m_default_text_clr      = wxGetApp().get_label_clr_default();

    m_main_sizer = new wxBoxSizer( wxVERTICAL );
    m_top_sizer = new wxBoxSizer( wxHORIZONTAL );

    const int side_margin = FromDIP(in_sidebar() ? SidebarLayout::SIDE_MARGIN : SidebarProps::ContentMargin());
    m_top_sizer->Add(m_undo_btn, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, side_margin);
    // BBS: model config
    if (m_presets_choice) {
        m_presets_choice->Reparent(m_top_panel);
        m_top_sizer->Add(m_presets_choice, 1, wxLEFT | wxALIGN_CENTER_VERTICAL, FromDIP(SidebarProps::ElementSpacing()));
    } else {
        m_top_sizer->AddSpacer(FromDIP(SidebarProps::ElementSpacing()));
        m_top_sizer->AddStretchSpacer(1);
    }

    const float scale_factor = /*wxGetApp().*/em_unit(this)*0.1;// GetContentScaleFactor();
#ifndef DISABLE_UNDO_SYS
    m_top_sizer->Add(m_undo_to_sys_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_top_sizer->AddSpacer(FromDIP(SidebarProps::IconSpacing()));
#endif
    if (m_btn_favorite)
        m_top_sizer->Add(m_btn_favorite, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(SidebarProps::IconSpacing()));
    m_top_sizer->Add(m_btn_save_preset, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(SidebarProps::IconSpacing()));
    if (m_btn_extruder_sync)
        m_top_sizer->Add(m_btn_extruder_sync, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(SidebarProps::IconSpacing()));
    m_top_sizer->Add(m_btn_delete_preset, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(SidebarProps::IconSpacing()));
    m_top_sizer->Add(m_btn_search, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(SidebarProps::IconSpacing()));
    m_top_sizer->Add(m_search_item, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(SidebarProps::ContentMargin()));

    if (dynamic_cast<TabPrint*>(this) == nullptr) {
        // Settings views: Basic | Advanced | Bambu (dropdown when the row is narrow) replaced the "Advance" switch.
        m_static_title = nullptr;
        m_mode_view = new SettingsViewSelector(m_top_panel);
        m_top_sizer->AddSpacer(FromDIP(SidebarProps::ElementSpacing()));
        m_top_sizer->Add( m_mode_view, 0, wxALIGN_CENTER_VERTICAL);
    }

    m_top_sizer->AddSpacer(side_margin);

    m_top_panel->SetSizer(m_top_sizer);
    if (m_presets_choice)
        m_main_sizer->Add(m_top_panel, 0, wxEXPAND | wxUP | wxDOWN, m_em_unit);
    else
        m_top_panel->Hide();
    size_top_row();

#if 0
#ifdef _MSW_DARK_MODE
    // Sizer with buttons for mode changing
    if (wxGetApp().tabs_as_menu())
#endif
        m_mode_sizer = new ModeSizer(panel, int (0.5*em_unit(this)));

    const float scale_factor = /*wxGetApp().*/em_unit(this)*0.1;// GetContentScaleFactor();
    m_hsizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(m_hsizer, 0, wxEXPAND | wxBOTTOM, 3);
    m_hsizer->Add(m_presets_choice, 0, wxLEFT | wxRIGHT | wxTOP | wxALIGN_CENTER_VERTICAL, 3);
    m_hsizer->AddSpacer(int(4*scale_factor));
    m_hsizer->Add(m_btn_save_preset, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(4 * scale_factor));
    m_hsizer->Add(m_btn_delete_preset, 0, wxALIGN_CENTER_VERTICAL);
    if (m_btn_edit_ph_printer) {
        m_hsizer->AddSpacer(int(4 * scale_factor));
        m_hsizer->Add(m_btn_edit_ph_printer, 0, wxALIGN_CENTER_VERTICAL);
    }
    m_hsizer->AddSpacer(int(/*16*/8 * scale_factor));
    m_hsizer->Add(m_btn_hide_incompatible_presets, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(8 * scale_factor));
    m_hsizer->Add(m_question_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(32 * scale_factor));
    m_hsizer->Add(m_undo_to_sys_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->Add(m_undo_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(32 * scale_factor));
    m_hsizer->Add(m_search_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(8*scale_factor));
    m_hsizer->Add(m_btn_compare_preset, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(16*scale_factor));
    // m_hsizer->AddStretchSpacer(32);
    // StretchSpacer has a strange behavior under OSX, so
    // There is used just additional sizer for m_mode_sizer with right alignment
    if (m_mode_sizer) {
        auto mode_sizer = new wxBoxSizer(wxVERTICAL);
        // Don't set the 2nd parameter to 1, making the sizer rubbery scalable in Y axis may lead
        // to wrong vertical size assigned to wxBitmapComboBoxes, see GH issue #7176.
        mode_sizer->Add(m_mode_sizer, 0, wxALIGN_RIGHT);
        m_hsizer->Add(mode_sizer, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, wxOSX ? 15 : 10);
    }

    //Horizontal sizer to hold the tree and the selected page.
    m_hsizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(m_hsizer, 1, wxEXPAND, 0);

    //left vertical sizer
    m_left_sizer = new wxBoxSizer(wxVERTICAL);
    m_hsizer->Add(m_left_sizer, 0, wxEXPAND | wxLEFT | wxTOP | wxBOTTOM, 3);
#endif
    // tree
    // Edge: the sidebar's settings pages (process, object, part, layer range, plate) are tabs that wrap onto as many
    // rows as they need: they no longer fit in one at the sidebar's usual width. The preset dialogs keep the row of tabs.
    const long page_style = wxTR_NO_BUTTONS | wxTR_HIDE_ROOT | wxTR_SINGLE | wxTR_NO_LINES | wxBORDER_NONE | wxWANTS_CHARS | wxTR_FULL_ROW_HIGHLIGHT;
    const bool in_dialog  = m_type == Preset::TYPE_FILAMENT || m_type == Preset::TYPE_SLA_MATERIAL || m_type == Preset::TYPE_PRINTER;
    if (in_dialog)
        m_tabctrl = new TabCtrl(panel, wxID_ANY, wxDefaultPosition, wxSize(20 * m_em_unit, -1), page_style);
    else {
        auto *tabs = new TabWrap(panel, wxID_ANY, wxDefaultPosition, wxSize(20 * m_em_unit, -1), page_style);
        tabs->SetChangesColour(m_modified_label_clr);
        tabs->SetChangesTooltip([](int count) {
            return wxString::Format(_L_PLURAL("%d setting changed", "%d settings changed", count), count);
        });
        m_tabctrl = tabs;
    }
    m_tabctrl->Bind(wxEVT_RIGHT_DOWN, [this](auto &e) {}); // disable right select
    m_tabctrl->SetFont(Label::Body_14);
    //m_left_sizer->Add(m_tabctrl, 1, wxEXPAND);
    const int img_sz = int(32 * scale_factor + 0.5f);
    m_icons = new wxImageList(img_sz, img_sz, false, 1);
    // Index of the last icon inserted into $self->{icons}.
    m_icon_count = -1;
    m_tabctrl->AssignImageList(m_icons);
    wxGetApp().UpdateDarkUI(m_tabctrl);

    // Delay processing of the following handler until the message queue is flushed.
    // This helps to process all the cursor key events on Windows in the tree control,
    // so that the cursor jumps to the last item.
    m_tabctrl->Bind(wxEVT_TAB_SEL_CHANGED, [this](wxCommandEvent& event) {
#ifdef __linux__
        // Events queue is opposite On Linux. wxEVT_SET_FOCUS invokes after wxEVT_TAB_SEL_CHANGED,
        // and a result wxEVT_KILL_FOCUS doesn't invoke for the TextCtrls.
        // So, call SetFocus explicitly for this control before changing of the selection
        m_tabctrl->SetFocus();
#endif
            if (!m_disable_tree_sel_changed_event && !m_pages.empty()) {
                if (m_page_switch_running)
                    m_page_switch_planned = true;
                else {
                    m_page_switch_running = true;
                    do {
                        m_page_switch_planned = false;
                        m_tabctrl->Update();
                    } while (this->tree_sel_change_delayed(event));
                    m_page_switch_running = false;
                }
            }
        });

    m_tabctrl->Bind(wxEVT_KEY_DOWN, &Tab::OnKeyDown, this);

    m_main_sizer->Add(m_tabctrl, 1, wxEXPAND | wxALL, 0 );

    this->SetSizer(m_main_sizer);
    //this->Layout();
    m_page_view = m_parent->get_paged_view();

    // Initialize the page.
/*#ifdef __WXOSX__
    auto page_parent = m_tmp_panel;
#else
    auto page_parent = this;
#endif

    m_page_view = new wxScrolledWindow(page_parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
    m_page_sizer = new wxBoxSizer(wxVERTICAL);
    m_page_view->SetSizer(m_page_sizer);
    m_page_view->SetScrollbars(1, 20, 1, 2);
    m_hsizer->Add(m_page_view, 1, wxEXPAND | wxLEFT, 5);*/

    //m_btn_compare_preset->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) { compare_preset(); }));
    m_btn_save_preset->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) { save_preset(); }));
    m_btn_delete_preset->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) { delete_preset(); }));
    /*m_btn_hide_incompatible_presets->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) {
        toggle_show_hide_incompatible();
    }));

    if (m_btn_edit_ph_printer)
        m_btn_edit_ph_printer->Bind(wxEVT_BUTTON, [this](wxCommandEvent e) {
            if (m_preset_bundle->physical_printers.has_selection())
                m_presets_choice->edit_physical_printer();
            else
                m_presets_choice->add_physical_printer();
        });*/

    bind_custom_view_page_menu();

    // Initialize the DynamicPrintConfig by default keys/values.
    build();

    // ys_FIXME: Following should not be needed, the function will be called later
    // (update_mode->update_visibility->rebuild_page_tree). This does not work, during the
    // second call of rebuild_page_tree m_tabctrl->GetFirstVisibleItem(); returns zero
    // for some unknown reason (and the page is not refreshed until user does a selection).
    rebuild_page_tree();

    m_completed = true;
}

void Tab::add_scaled_button(wxWindow* parent,
                            ScalableButton** btn,
                            const std::string& icon_name,
                            const wxString& label/* = wxEmptyString*/,
                            long style /*= wxBU_EXACTFIT | wxNO_BORDER*/)
{
    *btn = new ScalableButton(parent, wxID_ANY, icon_name, label, wxDefaultSize, wxDefaultPosition, style, true);
    (*btn)->SetBackgroundColour(parent->GetBackgroundColour());
    m_scaled_buttons.push_back(*btn);
}

void Tab::add_scaled_bitmap(wxWindow* parent,
                            ScalableBitmap& bmp,
                            const std::string& icon_name)
{
    bmp = ScalableBitmap(parent, icon_name);
    m_scaled_bitmaps.push_back(&bmp);
}

void Tab::load_initial_data()
{
    m_config = &m_presets->get_edited_preset().config;
    bool has_parent = m_presets->get_selected_preset_parent() != nullptr;
    m_bmp_non_system = has_parent ? &m_bmp_value_unlock : &m_bmp_white_bullet;
    m_ttg_non_system = has_parent ? &m_ttg_value_unlock : &m_ttg_white_bullet_ns;
    m_tt_non_system  = has_parent ? &m_tt_value_unlock  : &m_ttg_white_bullet_ns;
}

Slic3r::GUI::PageShp Tab::add_options_page(const wxString& title, const std::string& icon, bool is_extruder_pages /*= false*/)
{
    // Index of icon in an icon list $self->{icons}.
    auto icon_idx = 0;
    if (!icon.empty()) {
        icon_idx = (m_icon_index.find(icon) == m_icon_index.end()) ? -1 : m_icon_index.at(icon);
        if (icon_idx == -1) {
            // Add a new icon to the icon list.
            m_scaled_icons_list.push_back(ScalableBitmap(this, icon, 32, false, true));
            //m_icons->Add(m_scaled_icons_list.back().bmp());
            icon_idx = ++m_icon_count;
            m_icon_index[icon] = icon_idx;
        }

        if (m_category_icon.find(title) == m_category_icon.end()) {
            // Add new category to the category_to_icon list.
            m_category_icon[title] = icon;
        }
    }
    // Initialize the page.
    //BBS: GUI refactor
    PageShp page = std::make_shared<Page>(m_page_view, title, icon_idx, this);
//	page->SetBackgroundStyle(wxBG_STYLE_SYSTEM);
#ifdef __WINDOWS__
//	page->SetDoubleBuffered(true);
#endif //__WINDOWS__

    if (dynamic_cast<TabPrint*>(this)) {
        page->m_split_multi_line = true;
        page->m_option_label_at_right = true;
    }

    if (!is_extruder_pages)
        m_pages.push_back(page);

    page->set_config(m_config);
    return page;
}

// Names of categories is save in English always. We translate them only for UI.
// But category "Extruder n" can't be translated regularly (using _()), so
// just for this category we should splite the title and translate "Extruder" word separately
wxString Tab::translate_category(const wxString& title, Preset::Type preset_type)
{
    if (preset_type == Preset::TYPE_PRINTER && title.Contains("Extruder ")) {
        return _("Extruder") + title.SubString(8, title.Last());
    }
    return _(title);
}

void Tab::OnActivate()
{
    //BBS: GUI refactor
    //noUpdates seems not working
    //wxWindowUpdateLocker noUpdates(this);
/*#ifdef __WXOSX__
//    wxWindowUpdateLocker noUpdates(this);
    auto size = GetSizer()->GetSize();
    m_tmp_panel->GetSizer()->SetMinSize(size.x + m_size_move, size.y);
    Fit();
    m_size_move *= -1;
#endif // __WXOSX__*/

#ifdef __WXMSW__
    // Workaround for tooltips over Tree Controls displayed over excessively long
    // tree control items, stealing the window focus.
    //
    // In case the Tab was reparented from the MainFrame to the floating dialog,
    // the tooltip created by the Tree Control before reparenting is not reparented,
    // but it still points to the MainFrame. If the tooltip pops up, the MainFrame
    // is incorrectly focussed, stealing focus from the floating dialog.
    //
    // The workaround is to delete the tooltip control.
    // Vojtech tried to reparent the tooltip control, but it did not work,
    // and if the Tab was later reparented back to MainFrame, the tooltip was displayed
    // at an incorrect position, therefore it is safer to just discard the tooltip control
    // altogether.
    HWND hwnd_tt = TreeView_GetToolTips(m_tabctrl->GetHandle());
    if (hwnd_tt) {
	    HWND hwnd_toplevel 	= find_toplevel_parent(m_tabctrl)->GetHandle();
	    HWND hwnd_parent 	= ::GetParent(hwnd_tt);
	    if (hwnd_parent != hwnd_toplevel) {
	    	::DestroyWindow(hwnd_tt);
			TreeView_SetToolTips(m_tabctrl->GetHandle(), nullptr);
	    }
    }
#endif

    // BBS: select on first active
    if (!m_active_page)
        restore_last_select_item();

    //BBS: GUI refactor
    m_page_view->Freeze();

    // create controls on active page
    activate_selected_page([](){});
    //BBS: GUI refactor
    //m_main_sizer->Layout();
    m_parent->Layout();

#ifdef _MSW_DARK_MODE
    // Because of DarkMode we use our own Notebook (inherited from wxSiplebook) instead of wxNotebook
    // And it looks like first Layout of the page doesn't update a size of the m_presets_choice
    // So we have to set correct size explicitely
   /* if (wxSize ok_sz = wxSize(35 * m_em_unit, m_presets_choice->GetBestSize().y);
        ok_sz != m_presets_choice->GetSize()) {
        m_presets_choice->SetMinSize(ok_sz);
        m_presets_choice->SetSize(ok_sz);
        GetSizer()->GetItem(size_t(0))->GetSizer()->Layout();
        if (wxGetApp().tabs_as_menu())
            m_presets_choice->update();
    }*/
#endif // _MSW_DARK_MODE
    Refresh();

    //BBS: GUI refactor
    m_page_view->Thaw();
}

void Tab::update_label_colours()
{
    m_default_text_clr = wxGetApp().get_label_clr_default();
    if (m_sys_label_clr == wxGetApp().get_label_clr_sys() && m_modified_label_clr == wxGetApp().get_label_clr_modified())
        return;
    m_sys_label_clr = wxGetApp().get_label_clr_sys();
    m_modified_label_clr = wxGetApp().get_label_clr_modified();
    if (auto *tabs = dynamic_cast<TabWrap*>(m_tabctrl))
        tabs->SetChangesColour(m_modified_label_clr);

    //update options "decoration"
    for (const auto& opt : m_options_list)
    {
        const wxColour *color = &m_sys_label_clr;

        // value isn't equal to system value
        if ((opt.second & osSystemValue) == 0) {
            // value is equal to last saved
            if ((opt.second & osInitValue) != 0)
                color = &m_default_text_clr;
            // value is modified
            else
                color = &m_modified_label_clr;
        }
        if (Field* field = get_field(opt.first))
            field->set_label_colour(color);
        // A widget row has no Field, its Line holds the label colour.
        else if (Line* line = get_line(opt.first); line && line->widget)
            line->set_label_colour(color);
    }

    auto cur_item = m_tabctrl->GetFirstVisibleItem();
    if (cur_item < 0 || !m_tabctrl->IsVisible(cur_item))
        return;
    while (cur_item >= 0) {
        auto title = m_tabctrl->GetItemText(cur_item);
        for (auto page : m_pages)
        {
            if (translate_category(page->title(), m_type) != title)
                continue;

            const wxColor *clr = !page->m_is_nonsys_values ? &m_sys_label_clr :
                page->m_is_modified_values ? &m_modified_label_clr :
                (m_type < Preset::TYPE_COUNT ? &m_default_text_clr : &m_modified_label_clr);

            m_tabctrl->SetItemTextColour(cur_item, clr == &m_modified_label_clr ? *clr : StateColor(
                        std::make_pair(0x6B6B6C, (int) StateColor::NotChecked),
                        std::make_pair(*clr, (int) StateColor::Normal)));
            break;
        }
        cur_item = m_tabctrl->GetNextVisible(cur_item);
    }

    decorate();
}

void Tab::decorate()
{
    for (const auto& opt : m_options_list)
    {
        Field*      field = get_field(opt.first);
        // A widget row has no Field, its Line holds the label colour and the undo icons.
        Line*       widget_line = field ? nullptr : get_line(opt.first);
        if (!field && !(widget_line && widget_line->widget))
            continue;

        bool is_nonsys_value = false;
        bool is_modified_value = true;
        const ScalableBitmap* sys_icon  = &m_bmp_value_lock;
        const ScalableBitmap* icon      = &m_bmp_value_revert;

        const wxColour* color = m_is_default_preset ? &m_default_text_clr : &m_sys_label_clr;

        const wxString* sys_tt  = &m_tt_value_lock;
        const wxString* tt      = &m_tt_value_revert;

        // value isn't equal to system value
        if ((opt.second & osSystemValue) == 0) {
            is_nonsys_value = true;
            sys_icon = m_bmp_non_system;
            sys_tt = m_tt_non_system;
            // value is equal to last saved
            if ((opt.second & osInitValue) != 0)
                color = &m_default_text_clr;
            // value is modified
            else
                color = &m_modified_label_clr;
        }
        if ((opt.second & osInitValue) != 0)
        {
            is_modified_value = false;
            icon = &m_bmp_white_bullet;
            tt = &m_tt_white_bullet;
        }

        if (!field) {
            widget_line->set_undo_bitmap(icon);
            widget_line->set_undo_to_sys_bitmap(sys_icon);
            widget_line->set_undo_tooltip(tt);
            widget_line->set_undo_to_sys_tooltip(sys_tt);
            widget_line->set_label_colour(color);
            continue;
        }

        field->m_is_nonsys_value = is_nonsys_value;
        field->m_is_modified_value = is_modified_value;
        field->set_undo_bitmap(icon);
        //BBS: GUI refactor
        field->set_undo_to_sys_bitmap(sys_icon);
        field->set_undo_tooltip(tt);
        field->set_undo_to_sys_tooltip(sys_tt);
        field->set_label_colour(color);

        if (field->has_edit_ui())
            field->set_edit_bitmap(&m_bmp_edit_value);

    }

    if (m_active_page)
        m_active_page->refresh();
}

void Tab::destroy_flow_variant_header_controls()
{
    if (!m_flow_variant_view)
        return;

    wxWindow* widget = m_flow_variant_view->host
        ? static_cast<wxWindow*>(m_flow_variant_view->host)
        : static_cast<wxWindow*>(m_flow_variant_view->selector);
    if (widget == nullptr)
        return;

    if (auto* header_sizer = m_parent->get_page_header_sizer())
        header_sizer->Detach(widget);
    widget->Destroy();
    m_flow_variant_view->host     = nullptr;
    m_flow_variant_view->selector = nullptr;
    m_flow_variant_view->copy_btn = nullptr;
    // Per-nozzle process P1: children of the host, destroyed with it.
    m_flow_variant_view->nozzle_selector      = nullptr;
    m_flow_variant_view->nozzle_process_combo = nullptr;
    m_flow_variant_view->nozzle_apply_btn     = nullptr;
    m_flow_variant_view->nozzle_note          = nullptr;
    m_flow_variant_view->nozzle_mode_label    = nullptr;
    m_flow_variant_view->size_selector        = nullptr; // P5
    m_flow_variant_view->size_split_btn       = nullptr;
}

void Tab::register_flow_variant_view(ConfigFlowDomain domain,
                                     const std::vector<PageShp>& pages,
                                     std::function<const std::vector<std::string>&()> options,
                                     std::function<bool(const std::string&)> is_option)
{
    // A previously-registered view's selector lives in the shared page header (the
    // filament and printer tabs share one ParamsPanel); destroy it before replacing
    // the view so re-registration (e.g. TabPrinter's kinematics-page rebuild) does
    // not leave orphaned selectors stacked in the header.
    destroy_flow_variant_header_controls();
    m_flow_variant_view = std::make_unique<FlowVariantView>();
    m_flow_variant_view->domain = domain;
    m_flow_variant_view->pages = pages;
    m_flow_variant_view->options = std::move(options);
    m_flow_variant_view->is_option = std::move(is_option);

    refresh_flow_variant_view();
}

size_t Tab::flow_variant_view_index() const
{
    if (!m_flow_variant_view || m_flow_variant_view->modes.empty())
        return 0;

    const auto mode = std::find(m_flow_variant_view->modes.begin(),
                                m_flow_variant_view->modes.end(),
                                m_flow_variant_view->selected_mode);
    return mode == m_flow_variant_view->modes.end()
        ? 0
        : size_t(std::distance(m_flow_variant_view->modes.begin(), mode));
}

bool Tab::flow_variant_both_allowed() const
{
    // Both is always offered for non-printer domains as soon as more than one
    // flow mode exists; the filament's *_flow_support key no longer gates it.
    return m_flow_variant_view
        && m_flow_variant_view->domain != ConfigFlowDomain::Printer
        && m_flow_variant_view->modes.size() > 1;
}

int Tab::flow_variant_selector_index() const
{
    if (!m_flow_variant_view)
        return 0;
    if (m_flow_variant_view->edit_scope == FlowVariantView::EditScope::Both && flow_variant_both_allowed())
        return int(m_flow_variant_view->modes.size());
    return int(flow_variant_view_index());
}

void Tab::on_flow_variant_segment_selected(int index)
{
    if (!m_flow_variant_view || index < 0)
        return;

    const int both_index = int(m_flow_variant_view->modes.size());
    if (flow_variant_both_allowed() && index == both_index) {
        if (m_flow_variant_view->edit_scope == FlowVariantView::EditScope::Both)
            return;
        // Filament tab: persist filament_flow_support before entering Both on a
        // filament that does not carry the key yet, so the dual-write target
        // exists. ensure_flow_support_mode is a no-op when the key is present.
        if (m_config && m_flow_variant_view->domain == ConfigFlowDomain::Filament)
            ensure_flow_support_mode(*m_config, m_flow_variant_view->domain, FLOW_MODE_HIGH_FLOW);
        if (!enter_flow_variant_both()) {
            if (m_flow_variant_view->selector)
                m_flow_variant_view->selector->setSelected(flow_variant_selector_index());
            return;
        }
    } else if (size_t(index) < m_flow_variant_view->modes.size()) {
        m_flow_variant_view->edit_scope    = FlowVariantView::EditScope::ActiveMode;
        m_flow_variant_view->selected_mode = m_flow_variant_view->modes[size_t(index)];

        // Filament tab: switching to High flow must persist filament_flow_support
        // first, otherwise the mode would not survive saving the preset.
        if (m_config && m_flow_variant_view->domain == ConfigFlowDomain::Filament &&
            m_flow_variant_view->selected_mode == FLOW_MODE_HIGH_FLOW &&
            ensure_flow_support_mode(*m_config, m_flow_variant_view->domain, FLOW_MODE_HIGH_FLOW))
            update_dirty();
    } else {
        return;
    }

    refresh_flow_variant_view();
    Tab::reload_config();
    // Entering Both may copy a winner onto the other slot; mark the preset dirty.
    if (m_flow_variant_view && m_flow_variant_view->edit_scope == FlowVariantView::EditScope::Both)
        update_dirty();
    else
        update_changed_ui();
    toggle_options();
    update_visibility();
    m_parent->Layout();
}

bool Tab::enter_flow_variant_both()
{
    if (!flow_variant_both_allowed() || !m_config)
        return false;

    const bool has_standard = std::find(m_flow_variant_view->modes.begin(),
                                        m_flow_variant_view->modes.end(),
                                        FLOW_MODE_STANDARD) != m_flow_variant_view->modes.end();
    const bool has_high_flow = std::find(m_flow_variant_view->modes.begin(),
                                         m_flow_variant_view->modes.end(),
                                         FLOW_MODE_HIGH_FLOW) != m_flow_variant_view->modes.end();

    // Per-nozzle process P1: on another nozzle of a per-extruder process the two modes are that nozzle's
    // own Standard and High Flow slots.
    if (has_standard && has_high_flow && (m_flow_variant_view->selected_extruder > 0 || nozzle_size_slots_shown()) &&
        nozzle_slot_index("outer_wall_speed") >= 0) {
        const std::string saved_mode = m_flow_variant_view->selected_mode;
        auto slot_of = [this](const std::string& key, const char* mode) {
            m_flow_variant_view->selected_mode = mode;
            return nozzle_slot_index(key);
        };
        auto copy_slots = [this, &slot_of](const char* from, const char* to, bool check_only) {
            bool differ = false;
            for (const std::string& key : per_nozzle_process_options()) {
                const int src = slot_of(key, from), dst = slot_of(key, to);
                auto* opt = dynamic_cast<ConfigOptionVectorBase*>(m_config->option(key));
                if (src < 0 || dst < 0 || src == dst || opt == nullptr)
                    continue;
                const std::vector<std::string> values = opt->vserialize();
                if (values[size_t(src)] == values[size_t(dst)])
                    continue;
                differ = true;
                if (!check_only) {
                    std::unique_ptr<ConfigOption> copy(opt->clone());
                    opt->set_at(copy.get(), size_t(dst), size_t(src));
                }
            }
            return differ;
        };
        const bool differ = copy_slots(FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW, true);
        m_flow_variant_view->selected_mode = saved_mode;
        if (differ) {
            wxWindow* parent = wxGetApp().plater() ? static_cast<wxWindow*>(wxGetApp().plater()) : this;
            RichMessageDialog dlg(parent,
                _L("Standard and High flow settings of this nozzle differ. Choose which values to keep for both flow modes. "
                   "This will overwrite the other mode."),
                _L("Flow settings differ"),
                wxYES_NO | wxCANCEL | wxICON_QUESTION);
            dlg.SetYesNoCancelLabels(_L("Use Standard values"), _L("Use High-flow values"), _L("Cancel"));
            const int answer = dlg.ShowModal();
            if (answer == wxID_YES)
                copy_slots(FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW, false);
            else if (answer == wxID_NO)
                copy_slots(FLOW_MODE_HIGH_FLOW, FLOW_MODE_STANDARD, false);
            m_flow_variant_view->selected_mode = saved_mode;
            if (answer != wxID_YES && answer != wxID_NO)
                return false;
        }
    } else if (has_standard && has_high_flow &&
        flow_variant_slots_differ(*m_config, m_flow_variant_view->domain, FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW)) {
        wxWindow* parent = wxGetApp().plater() ? static_cast<wxWindow*>(wxGetApp().plater()) : this;
        RichMessageDialog dlg(parent,
            _L("Standard and High flow settings differ. Choose which values to keep for both flow modes. "
               "This will overwrite the other mode."),
            _L("Flow settings differ"),
            wxYES_NO | wxCANCEL | wxICON_QUESTION);
        dlg.SetYesNoCancelLabels(_L("Use Standard values"), _L("Use High-flow values"), _L("Cancel"));
        const int answer = dlg.ShowModal();
        if (answer == wxID_YES)
            copy_flow_variant_slot(*m_config, m_flow_variant_view->domain, FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW);
        else if (answer == wxID_NO)
            copy_flow_variant_slot(*m_config, m_flow_variant_view->domain, FLOW_MODE_HIGH_FLOW, FLOW_MODE_STANDARD);
        else
            return false;
    }

    m_flow_variant_view->edit_scope = FlowVariantView::EditScope::Both;
    const auto standard = std::find(m_flow_variant_view->modes.begin(),
                                    m_flow_variant_view->modes.end(),
                                    FLOW_MODE_STANDARD);
    m_flow_variant_view->selected_mode = (standard == m_flow_variant_view->modes.end())
        ? m_flow_variant_view->modes.front()
        : *standard;
    return true;
}

void Tab::on_copy_standard_to_high_flow()
{
    if (!m_flow_variant_view || !m_config)
        return;
    if (std::find(m_flow_variant_view->modes.begin(), m_flow_variant_view->modes.end(), FLOW_MODE_HIGH_FLOW)
        == m_flow_variant_view->modes.end())
        return;

    if (flow_variant_slots_differ(*m_config, m_flow_variant_view->domain, FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW)) {
        wxWindow* parent = wxGetApp().plater() ? static_cast<wxWindow*>(wxGetApp().plater()) : this;
        MessageDialog dlg(parent,
            _L("High flow settings already differ from Standard. Overwrite High flow with Standard values?"),
            _L("Copy Standard to High flow"),
            wxYES_NO | wxICON_WARNING);
        if (dlg.ShowModal() != wxID_YES)
            return;
    }

    copy_flow_variant_slot(*m_config, m_flow_variant_view->domain, FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW);
    refresh_flow_variant_view();
    Tab::reload_config();
    update_dirty();
    toggle_options();
    update_visibility();
    m_parent->Layout();
}

static void collect_page_option_keys(const Page *page, std::set<std::string> &keys)
{
    if (page == nullptr)
        return;
    for (const ConfigOptionsGroupShp &group : page->m_optgroups) {
        if (!group)
            continue;
        for (const auto &option : group->opt_map())
            keys.insert(option.second.first);
    }
}

static int printer_page_extruder_index(const Page *page, size_t extruder_count)
{
    if (page == nullptr)
        return -1;
    for (size_t i = 0; i < extruder_count; ++i) {
        const int n = int(i + 1);
        if (page->title() == wxString::Format(_L("Extruder %d"), n) || page->title() == wxString::Format("Extruder %d", n))
            return int(i);
    }
    return -1;
}

void Tab::update_extruder_sync_button()
{
    if (m_btn_extruder_sync == nullptr)
        return;
    bool show = false;
    if (!m_searching && m_config != nullptr && m_active_page != nullptr) {
        if (m_type == Preset::TYPE_PRINTER) {
            const auto *nozzles = dynamic_cast<const ConfigOptionVectorBase *>(m_config->option("nozzle_diameter"));
            const size_t count  = nozzles == nullptr ? 0 : nozzles->size();
            show = count >= 2 && printer_page_extruder_index(m_active_page, count) >= 0;
        } else if (m_flow_variant_view && m_flow_variant_view->edit_scope != FlowVariantView::EditScope::Both) {
            const bool on_flow_page = std::any_of(m_flow_variant_view->pages.begin(), m_flow_variant_view->pages.end(),
                                                  [this](const PageShp &page) { return m_active_page == page.get(); });
            if (on_flow_page && !(m_type == Preset::TYPE_FILAMENT && m_flow_variant_view->selected_size > 0.)) {
                if (m_type == Preset::TYPE_PRINT && process_nozzles_split(*m_config))
                    show = m_flow_variant_view->nozzle_labels.size() >= 2;
                else if (m_type == Preset::TYPE_PRINT && process_has_diameter_slots(*m_config))
                    show = process_slot_diameters(*m_config).size() >= 2 && m_flow_variant_view->selected_size > 0.;
                else
                    show = m_flow_variant_view->modes.size() >= 2;
            }
        }
    }
    if (m_btn_extruder_sync->Show(show))
        m_top_panel->Layout();
}

void Tab::sync_extruder_params()
{
    if (m_config == nullptr || m_presets == nullptr)
        return;

    ExtruderSyncRequest request;
    request.type   = m_type;
    request.edited = m_config;
    request.saved  = &m_presets->get_selected_preset().config;
    collect_page_option_keys(m_active_page, request.open_page_keys);

    DynamicPrintConfig printer_view;
    if (m_preset_bundle != nullptr) {
        printer_view = m_preset_bundle->printers.get_edited_preset().config;
        if (const ConfigOption *volumes = m_preset_bundle->project_config.option("nozzle_volume_type"))
            printer_view.set_key_value("nozzle_volume_type", volumes->clone());
        request.printer = &printer_view;
    }

    if (m_type == Preset::TYPE_PRINTER) {
        const auto *nozzles = dynamic_cast<const ConfigOptionVectorBase *>(m_config->option("nozzle_diameter"));
        const size_t count  = nozzles == nullptr ? 0 : nozzles->size();
        request.source_extruder = printer_page_extruder_index(m_active_page, count);
        for (const PageShp &page : m_pages) {
            if (printer_page_extruder_index(page.get(), count) < 0)
                continue;
            std::set<std::string> keys;
            collect_page_option_keys(page.get(), keys);
            request.keys.insert(request.keys.end(), keys.begin(), keys.end());
        }
        std::sort(request.keys.begin(), request.keys.end());
        request.keys.erase(std::unique(request.keys.begin(), request.keys.end()), request.keys.end());
    } else {
        if (m_flow_variant_view == nullptr)
            return;
        request.flow_modes       = m_flow_variant_view->modes;
        request.source_flow_mode = m_flow_variant_view->selected_mode.empty() ? FLOW_MODE_STANDARD : m_flow_variant_view->selected_mode;
        request.source_nozzle    = m_flow_variant_view->selected_extruder;
        request.source_size      = m_flow_variant_view->selected_size;
        request.process_split_nozzle = m_type == Preset::TYPE_PRINT && process_nozzles_split(*m_config);
        request.process_split_size   = m_type == Preset::TYPE_PRINT && process_has_diameter_slots(*m_config);
        request.sizes                = process_slot_diameters(*m_config);
        for (const PageShp &page : m_flow_variant_view->pages) {
            std::set<std::string> keys;
            collect_page_option_keys(page.get(), keys);
            request.keys.insert(request.keys.end(), keys.begin(), keys.end());
        }
        std::sort(request.keys.begin(), request.keys.end());
        request.keys.erase(std::unique(request.keys.begin(), request.keys.end()), request.keys.end());
    }

    const ExtruderSyncPlan plan = plan_extruder_sync(request);
    if (plan.rows.empty() || plan.columns.size() < 2) {
        MessageDialog md(this, _L("No parameters need to be copied."), _L("Copy parameters"), wxICON_INFORMATION | wxOK);
        md.ShowModal();
        return;
    }

    UnsavedChangesDialog::SyncExtruderParams params;
    params.config = m_config;
    params.source = plan.source_column;
    wxString to_names;
    for (size_t c = 0; c < plan.columns.size(); ++c) {
        params.titles.push_back(from_u8(plan.columns[c].title));
        if (int(c) != plan.source_column)
            to_names += (to_names.empty() ? "" : ", ") + params.titles.back();
    }
    for (const ExtruderSyncRow &row : plan.rows) {
        UnsavedChangesDialog::SyncExtruderParams::Positions positions;
        positions.index = row.target_indexes;
        if (plan.source_column >= 0 && size_t(plan.source_column) < positions.index.size())
            positions.index[size_t(plan.source_column)] = row.source_index;
        params.positions.emplace(row.key, std::move(positions));
        if (row.modified)
            params.modified.insert(row.key);
        if (row.initially_ticked)
            params.ticked.insert(row.key);
        const ConfigOptionDef *def = print_config_def.get(row.key);
        const std::string label = def ? (def->full_label.empty() ? def->label : def->full_label) : row.key;
        params.labels[row.key] = label.empty() ? from_u8(row.key) : _L(label);
    }

    const wxString from_name = params.titles[size_t(plan.source_column)];
    const wxString title     = _L("Copy parameters");
    const wxString header    = wxString::Format(_L("Copy the following parameters of %s to %s?"), from_name, to_names);
    UnsavedChangesDialog dlg(title, header, m_type, std::move(params));
    dlg.ShowModal();
    if (!dlg.transfer_changes())
        return;

    const auto selection = dlg.get_sync_selection();
    if (!apply_extruder_sync(*m_config, plan, selection))
        return;
    refresh_flow_variant_view();
    Tab::reload_config();
    update_dirty();
    update_changed_ui();
    toggle_options();
    update_visibility();
    if (m_active_page)
        m_active_page->update_visibility(view_filter(), true);
    m_parent->Layout();
}

void Tab::maybe_dual_write_flow_variant(const std::string& opt_key)
{
    if (!m_flow_variant_view || !m_config)
        return;
    if (m_flow_variant_view->edit_scope != FlowVariantView::EditScope::Both)
        return;
    if (!m_flow_variant_view->is_option(opt_key))
        return;
    // Per-nozzle process P1: a field bound to the selected nozzle's slot writes that nozzle's other mode.
    if (const int slot = nozzle_slot_index(opt_key); slot >= 0 && nozzle_size_slots_shown()) {
        // P5: the other flow mode of the shown size.
        auto* opt = dynamic_cast<ConfigOptionVectorBase*>(m_config->option(opt_key));
        if (opt == nullptr)
            return;
        std::unique_ptr<ConfigOption> source(opt->clone());
        for (const FilamentVolumeType mode : { fvtStandard, fvtHighFlow }) {
            const int other = process_diameter_slot(*m_config, opt_key, m_flow_variant_view->selected_size, mode);
            if (other >= 0 && other != slot)
                opt->set_at(source.get(), size_t(other), size_t(slot));
        }
        return;
    }
    if (const int slot = nozzle_slot_index(opt_key); slot >= 0) {
        auto* opt = dynamic_cast<ConfigOptionVectorBase*>(m_config->option(opt_key));
        const std::vector<std::vector<size_t>> slots = process_extruder_variant_slots(*m_config);
        const auto* variants = m_config->option<ConfigOptionStrings>("print_extruder_variant");
        const size_t e = m_flow_variant_view->selected_extruder;
        if (opt == nullptr || variants == nullptr || e >= slots.size())
            return;
        std::unique_ptr<ConfigOption> source(opt->clone());
        for (size_t s : slots[e])
            if (int(s) != slot && process_variant_flow_mode(variants->values[s]) >= 0)
                opt->set_at(source.get(), s, size_t(slot));
        return;
    }
    replicate_flow_variant_value(*m_config, opt_key, flow_variant_view_index(), m_flow_variant_view->modes);
}

// ---- Per-nozzle process P1 (tests/design_per_nozzle_process.md D5) ------------------------------

// The "Speeds from" combo's section header rows ("System presets", ...) map to this, never to a preset.
static const char* const NOZZLE_COMBO_HEADER = "\x01section";

std::vector<wxString> Tab::nozzle_switch_labels() const
{
    std::vector<wxString> labels;
    if (m_type != Preset::TYPE_PRINT || !m_flow_variant_view || m_flow_variant_view->domain != ConfigFlowDomain::Process ||
        m_preset_bundle == nullptr)
        return labels;
    // Per-nozzle process P7: the sizes the nozzles carry in this project.
    const DynamicPrintConfig printer = m_preset_bundle->printer_config_with_project_sizes();
    if (!supports_nozzle_processes(printer))
        return labels;
    // Per-nozzle process P8: each nozzle has its own process profile (the selector at the top of the tab), so the Speed page
    // switches nozzles only for a process split per nozzle or per nozzle size (older presets and projects), to edit or link it.
    if (m_config == nullptr || !(process_nozzles_split(*m_config) || process_has_diameter_slots(*m_config)))
        return labels;
    const std::vector<double>& nozzles = printer.option<ConfigOptionFloats>("nozzle_diameter")->values;
    int        extruder_count = 0;
    // Bambu's two-extruder machines (H2D, H2C, X2D) name their nozzles; logical extruder 0 is the left one.
    const bool sided = nozzles.size() == 2 && printer.support_different_extruders(extruder_count);
    const bool mixed = has_mixed_nozzle_diameters(nozzles);
    for (size_t e = 0; e < nozzles.size(); ++e) {
        wxString label = sided ? (e == 0 ? _L("Left") : _L("Right")) : wxString::Format("T%d", int(e + 1));
        if (mixed)
            label += " " + from_u8(format_diameter_to_str(nozzles[e]));
        labels.push_back(label);
    }
    return labels;
}

bool Tab::nozzle_layout_splittable() const
{
    if (!m_flow_variant_view || m_flow_variant_view->nozzle_labels.empty() || m_config == nullptr)
        return false;
    return process_nozzles_splittable(*m_config, m_flow_variant_view->nozzle_labels.size());
}

bool Tab::nozzle_values_split() const
{
    return m_config != nullptr && process_nozzles_split(*m_config);
}

bool Tab::nozzle_size_slots_shown() const
{
    return m_type == Preset::TYPE_PRINT && m_flow_variant_view && m_config != nullptr && m_flow_variant_view->selected_size > 0. &&
           process_has_diameter_slots(*m_config);
}

int Tab::nozzle_slot_index(const std::string& key) const
{
    // Per-nozzle process P5: a process split by nozzle size shows the selected size's slot.
    if (nozzle_size_slots_shown())
        return process_diameter_slot(*m_config, key, m_flow_variant_view->selected_size,
                                     m_flow_variant_view->selected_mode == FLOW_MODE_HIGH_FLOW ? fvtHighFlow : fvtStandard);
    // Only a process the user split per nozzle is read per extruder; any other one prints every nozzle
    // from the flow-mode column, which is what the fields show then.
    if (!m_flow_variant_view || m_flow_variant_view->nozzle_labels.empty() || m_config == nullptr || !nozzle_layout_splittable())
        return -1;
    return process_nozzle_slot(*m_config, key, m_flow_variant_view->selected_extruder,
                               m_flow_variant_view->selected_mode == FLOW_MODE_HIGH_FLOW ? fvtHighFlow : fvtStandard);
}

std::string Tab::selected_nozzle_process() const
{
    if (!m_flow_variant_view || m_flow_variant_view->nozzle_labels.empty() || m_preset_bundle == nullptr)
        return std::string();
    const std::vector<std::string> selection = m_preset_bundle->nozzle_process_selection();
    const size_t e = m_flow_variant_view->selected_extruder;
    return e < selection.size() ? selection[e] : std::string();
}

void Tab::on_nozzle_selected(int index)
{
    if (!m_flow_variant_view || index < 0 || size_t(index) >= m_flow_variant_view->nozzle_labels.size())
        return;
    m_flow_variant_view->selected_extruder = size_t(index);
    refresh_flow_variant_view();
    Tab::reload_config();
    update_changed_ui();
    toggle_options();
    update_visibility();
    m_parent->Layout();
}

void Tab::on_nozzle_process_chosen(int row)
{
    if (!m_flow_variant_view || m_preset_bundle == nullptr || row < 0 ||
        size_t(row) >= m_flow_variant_view->nozzle_combo_names.size())
        return;
    const std::string name = m_flow_variant_view->nozzle_combo_names[size_t(row)];
    // A section header ("System presets", ...) is not a choice.
    if (name == NOZZLE_COMBO_HEADER || m_flow_variant_view->nozzle_process_combo->IsItemDisabled(unsigned(row)))
        return;
    if (m_preset_bundle->set_nozzle_process(m_flow_variant_view->selected_extruder, name)) {
        // Remembered per printer, saved with the project, and re-sliced like any other settings change.
        m_preset_bundle->export_selections(*wxGetApp().app_config);
        DynamicPrintConfig full = m_preset_bundle->full_config();
        if (wxGetApp().mainframe)
            wxGetApp().mainframe->on_config_changed(&full);
        if (wxGetApp().plater())
            wxGetApp().plater()->update_project_dirty_from_presets();
    }
    // The combo's own event is still running: rebuild nothing here, only refresh its contents later.
    wxGetApp().CallAfter([this]() {
        if (!m_flow_variant_view)
            return;
        refresh_nozzle_controls();
        Tab::reload_config();
        toggle_options();
        update_visibility();
        m_parent->Layout();
    });
}

void Tab::on_apply_nozzle_to_all()
{
    if (!m_flow_variant_view || m_config == nullptr || !nozzle_layout_splittable())
        return;
    // Per-nozzle process P5: not while the process is edited by nozzle size.
    if (!nozzle_values_split() && process_has_diameter_slots(*m_config))
        return;
    const size_t   e      = m_flow_variant_view->selected_extruder;
    const wxString nozzle = e < m_flow_variant_view->nozzle_labels.size() ? m_flow_variant_view->nozzle_labels[e] : wxString();
    bool changed = false;
    if (nozzle_values_split()) {
        // "Link nozzles": back to one set of values, the shown nozzle's. Ask when the others would lose values
        // of their own (YES = link: a phone or agent driving the GUI only gets here by asking to link).
        if (process_extruder_slots_differ(*m_config)) {
            wxWindow* parent = wxGetApp().plater() ? static_cast<wxWindow*>(wxGetApp().plater()) : this;
            MessageDialog dlg(parent,
                format_wxstr(_L("Use the %1% values for all nozzles? The other nozzles' own values will be discarded."), nozzle),
                _L("Link nozzles"), wxYES_NO | wxICON_QUESTION);
            if (dlg.ShowModal() != wxID_YES)
                return;
        }
        changed = link_process_nozzles(*m_config, e, &m_presets->get_selected_preset().config);
    } else {
        // "Edit nozzles separately": every nozzle starts from what it prints now (libslic3r NozzleProcess).
        changed = split_process_per_nozzle(*m_config, m_flow_variant_view->nozzle_labels.size());
    }
    if (!changed)
        return;
    refresh_flow_variant_view();
    Tab::reload_config();
    update_dirty();
    toggle_options();
    update_visibility();
    m_parent->Layout();
    // The flag decides which slots the slicer reads: re-slice like any other edit.
    if (wxGetApp().mainframe)
        wxGetApp().mainframe->on_config_changed(m_config);
}

// Show `text` in the combo shortened to its width, so a long preset name never pushes anything aside.
static void set_ellipsized_combo_label(::ComboBox* combo, const wxString& text)
{
    if (combo == nullptr)
        return;
    const int width = combo->GetClientSize().x - combo->FromDIP(28); // the drop-down arrow
    if (width <= 0) {
        combo->SetLabel(text);
        return;
    }
    wxClientDC dc(combo);
    dc.SetFont(combo->GetFont());
    combo->SetLabel(wxControl::Ellipsize(text, dc, wxELLIPSIZE_END, width));
    combo->SetToolTip(text);
}

void Tab::refresh_nozzle_controls()
{
    FlowVariantView* view = m_flow_variant_view.get();
    if (view == nullptr || view->nozzle_process_combo == nullptr || m_preset_bundle == nullptr)
        return;
    const size_t e = view->selected_extruder;
    const wxString nozzle = e < view->nozzle_labels.size() ? view->nozzle_labels[e] : wxString();
    ::ComboBox* combo = view->nozzle_process_combo;

    // Use Global Setting, then the candidates grouped like the sidebar's process combo: favourites
    // (starred in the process combo), system presets, user presets. Header rows cannot be picked.
    view->nozzle_combo_names.clear();
    combo->Clear();
    combo->Append(_L("Use Global Setting"));
    view->nozzle_combo_names.emplace_back();
    std::vector<std::string> favourites, system, user;
    const std::set<std::string> starred = FavoriteFilamentsUI::load(FavoriteFilamentsUI::Kind::Process);
    for (const std::string& name : m_preset_bundle->nozzle_process_candidates(e)) {
        const Preset* preset = m_preset_bundle->prints.find_preset(name, false);
        if (preset == nullptr)
            continue;
        if (starred.count(FavoriteFilamentsUI::key_for(*preset)) > 0)
            favourites.push_back(name);
        (preset->is_system ? system : user).push_back(name);
    }
    auto add_section = [&](const wxString& title, const std::vector<std::string>& names, const wxString& prefix) {
        if (names.empty())
            return;
        combo->Append(title);
        view->nozzle_combo_names.emplace_back(NOZZLE_COMBO_HEADER);
        combo->SetItemDisabled(combo->GetCount() - 1);
        for (const std::string& name : names) {
            combo->Append(prefix + from_u8(name));
            view->nozzle_combo_names.push_back(name);
        }
    };
    add_section(_L("Favorite process presets"), favourites, wxString::FromUTF8("\xE2\x98\x85 ")); // a star
    add_section(_L("System presets"), system, wxString());
    add_section(_L("User presets"), user, wxString());

    const std::string current = selected_nozzle_process();
    auto it = std::find(view->nozzle_combo_names.begin(), view->nozzle_combo_names.end(), current);
    if (it == view->nozzle_combo_names.end()) {
        combo->Append(from_u8(current));
        view->nozzle_combo_names.push_back(current);
        it = view->nozzle_combo_names.end() - 1;
    }
    const int row = int(it - view->nozzle_combo_names.begin());
    combo->SetSelection(row);
    set_ellipsized_combo_label(combo, current.empty() ? _L("Use Global Setting") : from_u8(current));

    const bool splittable = nozzle_layout_splittable();
    const bool split      = splittable && nozzle_values_split();
    // P2: one testable rule (libslic3r nozzle_split_control) decides the button; the old rule also required the
    // process's slot layout to cover exactly these nozzles, which kept it greyed out for many processes.
    const NozzleSplitControl control = nozzle_split_control(view->nozzle_labels.size(), !current.empty(), split);
    BOOST_LOG_TRIVIAL(info) << "per-nozzle process: nozzle " << e + 1 << " of " << view->nozzle_labels.size()
                            << ", own process '" << current << "', split " << split << " -> button state " << int(control);
    wxString note;
    if (!current.empty())
        note = format_wxstr(_L("%1% takes its speeds, accelerations, jerk and its wall, infill, top surface, support and first-layer line widths from \"%2%\". Layer height, walls and infill settings come from this process."),
                            nozzle, from_u8(current));
    else if (split)
        note = format_wxstr(_L("The fields below are %1%'s."), nozzle);
    else if (e > 0)
        note = _L("All nozzles without a process of their own share these values.");
    // P2: which filaments print on the shown nozzle (the sidebar's filament menu assigns them).
    {
        wxString on_nozzle;
        const std::vector<size_t> nozzles = m_preset_bundle->filament_nozzles_for_hand_set_sides(Sidebar::current_plate_manual_map());
        for (size_t f = 0; f < nozzles.size(); ++f)
            if (nozzles[f] == e)
                on_nozzle += (on_nozzle.empty() ? "" : ", ") + wxString::Format("%d", int(f + 1));
        const wxString filaments = on_nozzle.empty() ? format_wxstr(_L("No filament prints on %1%."), nozzle) :
                                                       format_wxstr(_L("Filaments on %1%: %2%."), nozzle, on_nozzle);
        note = note.empty() ? filaments : note + " " + filaments;
    }
    if (view->nozzle_note != nullptr) {
        view->nozzle_note->SetLabel(note);
        if (view->host != nullptr && view->host->GetClientSize().x > FromDIP(60))
            view->nozzle_note->Wrap(view->host->GetClientSize().x - FromDIP(8));
        view->nozzle_note->SetToolTip(note);
        view->nozzle_note->Show(!note.empty());
    }
    if (view->nozzle_mode_label != nullptr)
        view->nozzle_mode_label->Show(split);
    if (view->nozzle_apply_btn != nullptr) {
        view->nozzle_apply_btn->SetLabel(split ? _L("Link nozzles") : _L("Edit nozzles separately"));
        view->nozzle_apply_btn->SetToolTip(split ? _L("Edit all nozzles together again: every nozzle takes the values of the nozzle shown.") :
                                                   _L("Give each nozzle its own speeds, accelerations and jerk in this process. "
                                                      "Every nozzle starts from the values it prints with now."));
        // Always shown, so it can be found: disabled with the reason, in visible text, when it cannot act.
        const bool can_act = control == NozzleSplitControl::Split || control == NozzleSplitControl::Link;
        if (control == NozzleSplitControl::OwnProcess) {
            const wxString reason = format_wxstr(_L("%1% uses its own process profile: select %1% at the top of the Process tab to edit it."), nozzle);
            view->nozzle_apply_btn->SetToolTip(reason);
            if (view->nozzle_note != nullptr) {
                // Wrapped, not shortened: the reason must be readable in a narrow sidebar.
                view->nozzle_note->SetLabel(reason);
                if (view->host != nullptr && view->host->GetClientSize().x > FromDIP(60))
                    view->nozzle_note->Wrap(view->host->GetClientSize().x - FromDIP(8));
                view->nozzle_note->SetToolTip(note);
                view->nozzle_note->Show(true);
            }
        }
        // An enabled button in the accent style, so it never reads as greyed out (the Regular style's grey fill
        // looks the same enabled or not).
        view->nozzle_apply_btn->SetStyle(can_act ? ButtonStyle::Confirm : ButtonStyle::Disabled, ButtonType::Compact);
        view->nozzle_apply_btn->Enable(can_act);
        view->nozzle_apply_btn->Show(true);
    }
    // Per-nozzle process P5: "Edit by nozzle size" / "Link nozzle sizes", on a printer with nozzles of two or more
    // sizes (heads or rack) or for a process already split by size. Splitting per nozzle and per size exclude
    // each other.
    if (view->size_split_btn != nullptr) {
        const bool by_size = m_config != nullptr && process_has_diameter_slots(*m_config);
        const bool sizes   = m_preset_bundle != nullptr &&
                           printer_nozzle_sizes(m_preset_bundle->printer_config_with_project_sizes()).size() >= 2; // P7
        view->size_split_btn->SetLabel(by_size ? _L("Link nozzle sizes") : _L("Edit by nozzle size"));
        const bool can_act = by_size || (sizes && !split);
        view->size_split_btn->SetToolTip(by_size ? _L("Edit all nozzle sizes together again: every size takes the values of the size shown.") :
                                         split   ? _L("The nozzles are edited separately. Link them first to edit by nozzle size.") :
                                                   _L("Give each nozzle size its own speeds, accelerations and jerk in this process. Every "
                                                      "filament printing on a nozzle of that size, on any tool, uses them."));
        view->size_split_btn->SetStyle(can_act ? ButtonStyle::Confirm : ButtonStyle::Disabled, ButtonType::Compact);
        view->size_split_btn->Enable(can_act);
        view->size_split_btn->Show(by_size || sizes);
        if (by_size && view->nozzle_apply_btn != nullptr && !split) {
            view->nozzle_apply_btn->SetToolTip(_L("The process is edited by nozzle size. Link the sizes first to edit nozzles separately."));
            view->nozzle_apply_btn->SetStyle(ButtonStyle::Disabled, ButtonType::Compact);
            view->nozzle_apply_btn->Enable(false);
        }
        if (by_size && view->nozzle_note != nullptr) {
            const wxString size_note = format_wxstr(_L("Edited by nozzle size: the fields below are the %1% mm nozzles'. A nozzle with its own process (Speeds from) uses that process instead. Line widths per nozzle size are set on the Quality page (Line widths per nozzle)."),
                                                    from_u8(format_nozzle_diameter_word(view->selected_size)));
            view->nozzle_note->SetLabel(size_note);
            if (view->host != nullptr && view->host->GetClientSize().x > FromDIP(60))
                view->nozzle_note->Wrap(view->host->GetClientSize().x - FromDIP(8));
            view->nozzle_note->SetToolTip(size_note);
            view->nozzle_note->Show(true);
        }
    }
    if (view->host != nullptr)
        view->host->Layout();
}

void Tab::on_split_by_nozzle_size()
{
    if (!m_flow_variant_view || m_config == nullptr || m_preset_bundle == nullptr)
        return;
    bool changed = false;
    if (process_has_diameter_slots(*m_config)) {
        const std::vector<double> sizes = process_slot_diameters(*m_config);
        const double from = m_flow_variant_view->selected_size > 0. ? m_flow_variant_view->selected_size : (sizes.empty() ? 0. : sizes.front());
        wxWindow* parent = wxGetApp().plater() ? static_cast<wxWindow*>(wxGetApp().plater()) : this;
        MessageDialog dlg(parent,
            format_wxstr(_L("Use the %1% mm values for all nozzle sizes? The other sizes' own values will be discarded."),
                         from_u8(format_nozzle_diameter_word(from))),
            _L("Link nozzle sizes"), wxYES_NO | wxICON_QUESTION);
        if (dlg.ShowModal() != wxID_YES)
            return;
        changed = link_process_diameters(*m_config, from, &m_presets->get_selected_preset().config);
        m_flow_variant_view->selected_size = 0.;
    } else if (!nozzle_values_split()) {
        const std::vector<double> sizes = printer_nozzle_sizes(m_preset_bundle->printer_config_with_project_sizes()); // P7
        changed = split_process_per_diameter(*m_config, sizes);
        if (changed)
            m_flow_variant_view->selected_size = sizes.front();
    }
    if (!changed)
        return;
    refresh_flow_variant_view();
    Tab::reload_config();
    update_dirty();
    toggle_options();
    update_visibility();
    m_parent->Layout();
    // The slots decide what the slicer reads: re-slice like any other edit.
    if (wxGetApp().mainframe)
        wxGetApp().mainframe->on_config_changed(m_config);
}

std::vector<double> TabPrint::nozzle_size_choices() const
{
    return m_config != nullptr ? process_slot_diameters(*m_config) : std::vector<double>();
}

void Tab::enable_fields_of_nozzle_process()
{
    // Undo disable_fields_of_nozzle_process() of a previously selected nozzle; ConfigManipulation's own
    // rules run after this and still win.
    if (!m_flow_variant_view || m_flow_variant_view->nozzle_labels.empty())
        return;
    for (const std::string& key : per_nozzle_process_options())
        toggle_option(key, true);
}

void Tab::disable_fields_of_nozzle_process()
{
    // The selected nozzle takes these from its own process: the plate process's values shown here are not
    // used for it, so they are not editable for it either.
    if (selected_nozzle_process().empty())
        return;
    for (const std::string& key : per_nozzle_process_options())
        toggle_option(key, false);
}

void Tab::refresh_flow_variant_view()
{
    if (!m_flow_variant_view || !m_config)
        return;

    std::vector<std::string> modes;
    const auto* support = m_config->option<ConfigOptionStrings>(flow_support_key(m_flow_variant_view->domain));
    if (support != nullptr)
        modes = support->values;
    if (modes.empty())
        modes.emplace_back(FLOW_MODE_STANDARD);

    // Filament tab on a high-flow-capable machine: always offer the High flow
    // segment, even when the filament key doesn't carry it yet. The key is
    // persisted when the user switches to High flow or enters Both (see
    // on_flow_variant_segment_selected); until then the page keeps showing the
    // Standard slot, exactly like a filament without the key does today.
    if (m_flow_variant_view->domain == ConfigFlowDomain::Filament &&
        std::find(modes.begin(), modes.end(), FLOW_MODE_HIGH_FLOW) == modes.end() &&
        FlowType::printer_supports_high_flow()) {
        modes.emplace_back(FLOW_MODE_HIGH_FLOW);
    }

    if (std::find(modes.begin(), modes.end(), m_flow_variant_view->selected_mode) == modes.end())
    {
        const auto standard = std::find(modes.begin(), modes.end(), FLOW_MODE_STANDARD);
        m_flow_variant_view->selected_mode = (standard == modes.end()) ? modes.front() : *standard;
        m_flow_variant_view->edit_scope    = FlowVariantView::EditScope::ActiveMode;
    }

    // Per-nozzle process P1: the nozzle switch of a process tab on a multi-extruder printer.
    const std::vector<wxString> nozzle_labels = nozzle_switch_labels();
    if (m_flow_variant_view->selected_extruder >= nozzle_labels.size())
        m_flow_variant_view->selected_extruder = 0;
    // Per-nozzle process P5: the filament tab's Nozzle size switch.
    const std::vector<double> sizes = nozzle_size_choices();
    if (std::none_of(sizes.begin(), sizes.end(), [this](double d) { return same_nozzle_diameter(d, m_flow_variant_view->selected_size); }))
        m_flow_variant_view->selected_size = 0.;
    // The process tab's sizes have no All: one of them is always shown.
    if (!nozzle_size_has_all() && !sizes.empty() && !(m_flow_variant_view->selected_size > 0.))
        m_flow_variant_view->selected_size = sizes.front();
    auto size_index = [this, &sizes]() {
        for (size_t i = 0; i < sizes.size(); ++i)
            if (m_flow_variant_view->selected_size > 0. && same_nozzle_diameter(sizes[i], m_flow_variant_view->selected_size))
                return int(i);
        return int(sizes.size()); // All
    };

    if (m_flow_variant_view->selector == nullptr || modes != m_flow_variant_view->modes ||
        nozzle_labels != m_flow_variant_view->nozzle_labels || sizes != m_flow_variant_view->sizes)
    {
        if (modes != m_flow_variant_view->modes)
            m_flow_variant_view->edit_scope = FlowVariantView::EditScope::ActiveMode;

        destroy_flow_variant_header_controls();

        m_flow_variant_view->modes = modes;
        m_flow_variant_view->nozzle_labels = nozzle_labels;
        m_flow_variant_view->sizes = sizes;
        std::vector<wxString> labels;
        labels.reserve(modes.size() + 1);
        for (const std::string& mode : modes)
        {
            if (mode == FLOW_MODE_STANDARD)
                labels.emplace_back(_L("Standard flow"));
            else if (mode == FLOW_MODE_HIGH_FLOW)
                labels.emplace_back(_L("High flow"));
            else
            {
                std::string label = mode;
                std::replace(label.begin(), label.end(), '_', ' ');
                labels.emplace_back(from_u8(label));
            }
        }
        if (flow_variant_both_allowed())
            labels.emplace_back(_L("Both"));

        wxWindow* header = m_parent->get_page_header();
        auto* host = new wxPanel(header, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
        host->SetBackgroundColour(header->GetBackgroundColour());
        // Row 1: [Nozzle: Left | Right] (or T1..Tn) beside the Standard / High flow selector.
        // Row 2 (per-nozzle process P1): the process that nozzle prints with, Edit nozzles separately /
        // Apply to all nozzles, and a note. Two rows, so nothing is pushed off the right edge.
        auto* host_vsizer = new wxBoxSizer(wxVERTICAL);
        auto* host_sizer  = new wxBoxSizer(wxHORIZONTAL);
        host_vsizer->Add(host_sizer, 0, wxEXPAND);
        auto make_caption = [host](const wxString& text) {
            auto* caption = new wxStaticText(host, wxID_ANY, text);
            caption->SetFont(Label::Body_13);
            caption->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#262E30")));
            return caption;
        };

        if (!nozzle_labels.empty()) {
            host_sizer->Add(make_caption(_L("Nozzle") + ":"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
            m_flow_variant_view->nozzle_selector = new SegmentedToggle(host, nozzle_labels,
                                                                       int(m_flow_variant_view->selected_extruder),
                                                                       SegmentedToggle::Style::Pill);
            m_flow_variant_view->nozzle_selector->SetToolTip(_L("The nozzle whose speed settings this page shows"));
            host_sizer->Add(m_flow_variant_view->nozzle_selector, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(16));

            // Row 2: "Speeds from:" and the picker, which takes the rest of the width and shrinks with the
            // sidebar (its label is shortened to fit, the full name is in the tooltip).
            auto* row2 = new wxBoxSizer(wxHORIZONTAL);
            row2->Add(make_caption(_L("Speeds from") + ":"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
            auto* combo = new ::ComboBox(host, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(120), -1), 0,
                                         nullptr, wxCB_READONLY);
            combo->SetMinSize(wxSize(FromDIP(120), -1));
            combo->SetToolTip(_L("The process this nozzle takes its speeds, accelerations and jerk from. Layer height, "
                                 "walls, infill, line widths and supports always come from the global (plate) process."));
            combo->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& evt) { on_nozzle_process_chosen(evt.GetSelection()); });
            combo->Bind(wxEVT_SIZE, [this](wxSizeEvent& evt) {
                evt.Skip();
                wxGetApp().CallAfter([this]() {
                    if (m_flow_variant_view && m_flow_variant_view->nozzle_process_combo) {
                        const std::string current = selected_nozzle_process();
                        set_ellipsized_combo_label(m_flow_variant_view->nozzle_process_combo,
                                                   current.empty() ? _L("Use Global Setting") : from_u8(current));
                    }
                });
            });
            row2->Add(combo, 1, wxALIGN_CENTER_VERTICAL);
            m_flow_variant_view->nozzle_process_combo = combo;
            host_vsizer->Add(row2, 0, wxEXPAND | wxTOP, FromDIP(6));
            // Per-nozzle process P8: "Speeds from" is replaced by each nozzle's own process profile (the selector at the top
            // of the tab); the row stays built for the code that reads it, never shown.
            host_vsizer->Show(row2, false);

            // Row 3: the mode button on a row of its own, left-aligned, so no width can push it out of view;
            // the mode label beside it.
            auto* row3 = new wxBoxSizer(wxHORIZONTAL);
            auto* apply_btn = new Button(host, _L("Edit nozzles separately"));
            apply_btn->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
            apply_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_apply_nozzle_to_all(); });
            row3->Add(apply_btn, 0, wxALIGN_CENTER_VERTICAL);
            m_flow_variant_view->nozzle_apply_btn = apply_btn;
            auto* mode_label = new wxStaticText(host, wxID_ANY, _L("Nozzles edited separately"));
            mode_label->SetFont(Label::Body_12);
            mode_label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#009688")));
            row3->Add(mode_label, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
            m_flow_variant_view->nozzle_mode_label = mode_label;
            // Per-nozzle process P5: the same values for every nozzle of a size, on a printer with several sizes.
            auto* size_btn = new Button(host, _L("Edit by nozzle size"));
            size_btn->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
            size_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
                wxGetApp().CallAfter([this]() { on_split_by_nozzle_size(); });
            });
            row3->Add(size_btn, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
            m_flow_variant_view->size_split_btn = size_btn;
            host_vsizer->Add(row3, 0, wxTOP, FromDIP(6));

            // Row 4: the note, shortened to the width (full text in its tooltip).
            // Wraps to the width (refresh_nozzle_controls), so a disabled button's reason is never cut off.
            auto* note = new wxStaticText(host, wxID_ANY, wxEmptyString);
            note->SetFont(Label::Body_12);
            note->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#6B6B6B")));
            note->SetMinSize(wxSize(FromDIP(40), -1));
            host_vsizer->Add(note, 0, wxEXPAND | wxTOP, FromDIP(4));
            m_flow_variant_view->nozzle_note = note;

            m_flow_variant_view->nozzle_selector->bindSelectionCallback([this](int index) {
                // The toggle's own click is still running: switch after it returns.
                wxGetApp().CallAfter([this, index]() { on_nozzle_selected(index); });
            });
        }

        // Pill style = dark rounded container with a filled green selected
        // segment (Bambu-style segmented control), hosted in the frozen page header.
        m_flow_variant_view->selector = new SegmentedToggle(host,
                                                            labels,
                                                            flow_variant_selector_index(),
                                                            SegmentedToggle::Style::Pill);
        host_sizer->Add(m_flow_variant_view->selector, 0, wxALIGN_CENTER_VERTICAL);

        auto* copy_btn = new Button(host, _L("Copy Standard to High flow"));
        copy_btn->SetFont(Label::Body_12);
        copy_btn->SetBorderWidth(0);
        copy_btn->SetPaddingSize(wxSize(FromDIP(8), FromDIP(2)));
        copy_btn->SetCornerRadius(FromDIP(4));
        copy_btn->SetBackgroundColor(StateColor(std::pair(header->GetBackgroundColour(), (int)StateColor::Normal)));
        copy_btn->SetTextColor(StateColor(std::pair(wxColour("#009688"), (int)StateColor::Normal)));
        copy_btn->SetCanFocus(false);
        copy_btn->SetToolTip(_L("Copy all High-flow variant settings from Standard"));
        copy_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_copy_standard_to_high_flow(); });
        host_sizer->Add(copy_btn, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(10));
        m_flow_variant_view->copy_btn = copy_btn;

        // Per-nozzle process P5: [Nozzle size: 0.2 | 0.4 | 0.6 | 0.8 | All] under the flow selector. Combines with
        // it: the fields show the selected size's values for the selected flow type.
        if (!sizes.empty()) {
            std::vector<wxString> size_labels;
            for (double d : sizes)
                size_labels.push_back(from_u8(format_nozzle_diameter_word(d)));
            if (nozzle_size_has_all())
                size_labels.push_back(_L("All"));
            auto* size_row = new wxBoxSizer(wxHORIZONTAL);
            size_row->Add(make_caption(_L("Nozzle size") + ":"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
            m_flow_variant_view->size_selector = new SegmentedToggle(host, size_labels, size_index(), SegmentedToggle::Style::Pill);
            m_flow_variant_view->size_selector->SetToolTip(nozzle_size_has_all() ?
                _L("Values this filament takes on a nozzle of the chosen size. All shows the filament's own values, used on every "
                   "other nozzle. With a size chosen, an edit is kept for that size only; settings that cannot differ per nozzle "
                   "are locked. Values for one tool (T1 to Tn) are set in the Values per nozzle table.") :
                _L("The nozzle size whose speeds this page shows. Every filament printing on a nozzle of that size, on any tool, "
                   "uses them."));
            size_row->Add(m_flow_variant_view->size_selector, 0, wxALIGN_CENTER_VERTICAL);
            host_vsizer->Add(size_row, 0, wxTOP, FromDIP(6));
            m_flow_variant_view->size_selector->bindSelectionCallback([this](int index) {
                // The toggle's own click is still running: switch after it returns.
                wxGetApp().CallAfter([this, index]() { on_nozzle_size_segment(index); });
            });
        }

        host->SetSizer(host_vsizer);
        m_flow_variant_view->host = host;
        if (!nozzle_labels.empty())
            m_parent->get_page_header_sizer()->Add(host, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, FromDIP(10));
        else
            m_parent->get_page_header_sizer()->Add(host,
                                                   0,
                                                   wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT | wxTOP | wxBOTTOM,
                                                   FromDIP(10));
        m_flow_variant_view->selector->bindSelectionCallback([this](int index) {
            on_flow_variant_segment_selected(index);
        });
        header->Layout();
    }
    else if (m_flow_variant_view->selector != nullptr)
    {
        m_flow_variant_view->selector->setSelected(flow_variant_selector_index());
        if (m_flow_variant_view->nozzle_selector != nullptr)
            m_flow_variant_view->nozzle_selector->setSelected(int(m_flow_variant_view->selected_extruder));
        if (m_flow_variant_view->size_selector != nullptr)
            m_flow_variant_view->size_selector->setSelected(size_index());
    }
    refresh_nozzle_controls();

    update_flow_variant_view_visibility();

    // Both is editor-only: fields stay bound to the Standard (display) index.
    const int flow_index = int(flow_variant_view_index());
    for (const PageShp& page : m_flow_variant_view->pages)
    {
        for (const ConfigOptionsGroupShp& group : page->m_optgroups)
        {
            for (const auto& option : group->opt_map())
            {
                const std::string& key = option.second.first;
                if (m_flow_variant_view->is_option(key)) {
                    // Per-nozzle process P1: the selected nozzle's slot of a per-extruder process.
                    const int slot = nozzle_slot_index(key);
                    group->set_option_index(key, slot >= 0 ? slot : flow_index);
                }
            }
        }
    }
    // Per-nozzle process P5: the filament tab's size view follows the selection.
    after_flow_variant_view_refresh();
}

void Tab::on_nozzle_size_segment(int index)
{
    if (!m_flow_variant_view || index < 0)
        return;
    const std::vector<double>& sizes = m_flow_variant_view->sizes;
    const double size = size_t(index) < sizes.size() ? sizes[size_t(index)] : 0.;
    if (same_nozzle_diameter(size, m_flow_variant_view->selected_size))
        return;
    m_flow_variant_view->selected_size = size;
    refresh_flow_variant_view();
    Tab::reload_config();
    update_changed_ui();
    toggle_options();
    update_visibility();
    m_parent->Layout();
}

void Tab::update_flow_variant_view_visibility()
{
    // The dialog page header is shared by the filament and printer tabs. Only the
    // currently-active tab manages it; a background tab's refresh (e.g. a preset
    // reload) must not stomp the active tab's header or show a stale selector.
    wxWindow* host = m_flow_variant_view ? m_flow_variant_view->host : nullptr;
    if (host == nullptr && m_flow_variant_view)
        host = m_flow_variant_view->selector;

    if (m_parent->get_current_tab() != this) {
        if (host)
            host->Hide();
        return;
    }

    // "Frequent" only while it has such a setting.
    const auto has_variants = [this](const Page& page) {
        return page.view_key != CustomViewSets::frequent_page ||
               std::any_of(page.m_optgroups.begin(), page.m_optgroups.end(), [this](const ConfigOptionsGroupShp& group) {
                   return std::any_of(group->opt_map().begin(), group->opt_map().end(),
                                      [this](const auto& option) { return m_flow_variant_view->is_option(option.second.first); });
               });
    };
    const bool active_page_supports_flow_variants = m_flow_variant_view &&
        std::any_of(m_flow_variant_view->pages.begin(), m_flow_variant_view->pages.end(),
                    [&](const PageShp& page) { return m_active_page == page.get() && has_variants(*page); });
    const bool show = active_page_supports_flow_variants && host
                      && (m_flow_variant_view->modes.size() > 1 || !m_flow_variant_view->nozzle_labels.empty() ||
                          !m_flow_variant_view->sizes.empty());

    if (host) {
        // Reveal only this tab's host; hide any sibling selector left visible by
        // the other tab that shares this header.
        if (show) {
            for (wxWindow* sibling : m_parent->get_page_header()->GetChildren())
                if (sibling != host)
                    sibling->Hide();
        }
        host->Show(show);
        if (show && m_flow_variant_view->selector != nullptr)
            m_flow_variant_view->selector->Show(m_flow_variant_view->modes.size() > 1);
        if (m_flow_variant_view && m_flow_variant_view->copy_btn) {
            const bool show_copy = show
                && flow_variant_both_allowed()
                && m_flow_variant_view->edit_scope == FlowVariantView::EditScope::ActiveMode
                && m_flow_variant_view->selected_mode == FLOW_MODE_STANDARD
                && m_flow_variant_view->selected_extruder == 0
                && !nozzle_size_slots_shown()
                && std::find(m_flow_variant_view->modes.begin(), m_flow_variant_view->modes.end(), FLOW_MODE_HIGH_FLOW)
                    != m_flow_variant_view->modes.end();
            m_flow_variant_view->copy_btn->Show(show_copy);
        }
        host->Layout();
    }

    m_parent->show_page_header(show);
    update_extruder_sync_button();
}


// Update UI according to changes
void Tab::update_changed_ui()
{
    if (m_postpone_update_ui)
        return;

    const bool deep_compare = (m_type == Slic3r::Preset::TYPE_PRINTER ||
                               m_type == Slic3r::Preset::TYPE_SLA_MATERIAL);
    auto dirty_options = m_presets->current_dirty_options(deep_compare);
    auto nonsys_options = m_presets->current_different_from_parent_options(deep_compare);

    if (m_flow_variant_view && !deep_compare)
    {
        auto merge_flow_variant_options = [this](std::vector<std::string>& options,
                                                  std::vector<std::string> deep_options) {
            options.erase(std::remove_if(options.begin(), options.end(), [this](const std::string& key) {
                return m_flow_variant_view->is_option(key);
            }), options.end());
            for (const std::string& key : deep_options)
            {
                const size_t index_separator = key.find('#');
                const std::string base_key = key.substr(0, index_separator);
                if (m_flow_variant_view->is_option(base_key))
                    options.emplace_back(key);
            }
        };

        merge_flow_variant_options(
            dirty_options,
            m_presets->current_flow_variant_dirty_options(m_flow_variant_view->domain,
                                                          m_flow_variant_view->options()));
        merge_flow_variant_options(
            nonsys_options,
            m_presets->current_flow_variant_different_from_parent_options(m_flow_variant_view->domain,
                                                                          m_flow_variant_view->options()));
    }
    if (m_type == Preset::TYPE_PRINTER && static_cast<TabPrinter*>(this)->m_printer_technology == ptFFF) {
        TabPrinter* tab = static_cast<TabPrinter*>(this);
        if (tab->m_initial_extruders_count != tab->m_extruders_count)
            dirty_options.emplace_back("extruders_count");
        if (tab->m_sys_extruders_count != tab->m_extruders_count)
            nonsys_options.emplace_back("extruders_count");
    }

    for (auto& it : m_options_list)
        it.second = m_opt_status_value;

    for (auto opt_key : dirty_options)	m_options_list[opt_key] &= ~osInitValue;
    for (auto opt_key : nonsys_options)	m_options_list[opt_key] &= ~osSystemValue;

    if (m_flow_variant_view)
    {
        const bool both = m_flow_variant_view->edit_scope == FlowVariantView::EditScope::Both;
        const size_t current_index = flow_variant_view_index();
        for (const std::string& key : m_flow_variant_view->options())
        {
            // Per-nozzle process P1: a field showing another nozzle's slot is modified / non-system by that
            // slot alone (the per-mode lists above only cover the flow-mode columns).
            if (const int slot = nozzle_slot_index(key); slot >= 0 && (m_flow_variant_view->selected_extruder > 0 || nozzle_size_slots_shown())) {
                const auto* edited = dynamic_cast<const ConfigOptionVectorBase*>(m_config->option(key));
                auto differs = [edited, &key, slot](const Preset* reference) {
                    if (reference == nullptr || edited == nullptr)
                        return false;
                    const auto* ref = dynamic_cast<const ConfigOptionVectorBase*>(reference->config.option(key));
                    if (ref == nullptr || ref->size() <= size_t(slot))
                        return true;
                    return edited->vserialize()[size_t(slot)] != ref->vserialize()[size_t(slot)];
                };
                int flags = m_opt_status_value;
                if (differs(&m_presets->get_selected_preset()))
                    flags &= ~osInitValue;
                if (differs(m_presets->get_selected_preset_parent()))
                    flags &= ~osSystemValue;
                m_options_list[key] = flags;
                continue;
            }
            if (both) {
                int flags = m_opt_status_value;
                bool any = false;
                for (size_t index = 0; index < m_flow_variant_view->modes.size(); ++index) {
                    const auto it = m_options_list.find(key + "#" + std::to_string(index));
                    if (it != m_options_list.end()) {
                        flags &= it->second;
                        any = true;
                    }
                }
                if (any)
                    m_options_list[key] = flags;
            } else {
                const auto current = m_options_list.find(key + "#" + std::to_string(current_index));
                if (current != m_options_list.end())
                    m_options_list[key] = current->second;
            }
        }
    }

    // Per-nozzle process P5: the filament tab marks the values of the selected nozzle size.
    adjust_options_list();

    update_custom_dirty();

    // Bambu settings view: lines outside Bambu Studio's list that now differ from the system preset.
    update_view_exceptions();

    decorate();

    wxTheApp->CallAfter([this]() {
        if (parent()) //To avoid a crash, parent should be exist for a moment of a tree updating
            update_changed_tree_ui();
    });
    // BBS:
    update_undo_buttons();
}

void Tab::init_options_list()
{
    if (!m_options_list.empty())
        m_options_list.clear();

    for (const std::string& opt_key : m_config->keys())
        m_options_list.emplace(opt_key, m_opt_status_value);

    if (!m_flow_variant_view)
        return;

    const size_t flow_count = m_flow_variant_view->modes.empty() ? 1 : m_flow_variant_view->modes.size();
    for (const std::string& key : m_flow_variant_view->options())
    {
        if (!m_config->has(key))
            continue;

        for (size_t index = 0; index < flow_count; ++index)
            m_options_list.emplace(key + "#" + std::to_string(index), m_opt_status_value);
    }
}

template<class T>
void add_correct_opts_to_options_list(const std::string &opt_key, std::map<std::string, int>& map, Tab *tab, const int& value)
{
    T *opt_cur = static_cast<T*>(tab->m_config->option(opt_key));
    for (size_t i = 0; i < opt_cur->values.size(); i++)
        map.emplace(opt_key + "#" + std::to_string(i), value);
}

void TabPrinter::init_options_list()
{
    if (!m_options_list.empty())
        m_options_list.clear();

    for (const std::string& opt_key : m_config->keys())
    {
        if (opt_key == "printable_area" || opt_key == "bed_exclude_area" || opt_key == "thumbnails") {
            m_options_list.emplace(opt_key, m_opt_status_value);
            continue;
        }
        switch (m_config->option(opt_key)->type())
        {
        case coInts:	add_correct_opts_to_options_list<ConfigOptionInts		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coBools:	add_correct_opts_to_options_list<ConfigOptionBools		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coFloats:	add_correct_opts_to_options_list<ConfigOptionFloats		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coStrings:	add_correct_opts_to_options_list<ConfigOptionStrings	>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coPercents:add_correct_opts_to_options_list<ConfigOptionPercents	>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coPoints:	add_correct_opts_to_options_list<ConfigOptionPoints		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        // BBS
        case coEnums:   add_correct_opts_to_options_list<ConfigOptionInts       >(opt_key, m_options_list, this, m_opt_status_value);   break;
        default:		m_options_list.emplace(opt_key, m_opt_status_value);		break;
        }
    }
    if (m_printer_technology == ptFFF)
        m_options_list.emplace("extruders_count", m_opt_status_value);
}

void TabPrinter::msw_rescale()
{
    Tab::msw_rescale();

    if (m_reset_to_filament_color)
        m_reset_to_filament_color->msw_rescale();

    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();
}

void TabSLAMaterial::init_options_list()
{
    if (!m_options_list.empty())
        m_options_list.clear();

    for (const std::string& opt_key : m_config->keys())
    {
        if (opt_key == "compatible_prints" || opt_key == "compatible_printers") {
            m_options_list.emplace(opt_key, m_opt_status_value);
            continue;
        }
        switch (m_config->option(opt_key)->type())
        {
        case coInts:	add_correct_opts_to_options_list<ConfigOptionInts		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coBools:	add_correct_opts_to_options_list<ConfigOptionBools		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coFloats:	add_correct_opts_to_options_list<ConfigOptionFloats		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coStrings:	add_correct_opts_to_options_list<ConfigOptionStrings	>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coPercents:add_correct_opts_to_options_list<ConfigOptionPercents	>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coPoints:	add_correct_opts_to_options_list<ConfigOptionPoints		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        // BBS
        case coEnums:	add_correct_opts_to_options_list<ConfigOptionInts		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        default:		m_options_list.emplace(opt_key, m_opt_status_value);		break;
        }
    }
}

void Tab::get_sys_and_mod_flags(const std::string& opt_key, bool& sys_page, bool& modified_page)
{
    auto opt = m_options_list.find(opt_key);
    if (opt == m_options_list.end())
        return;
    // If the value is empty, clear the system flag
    if (opt_key == "compatible_printers" || opt_key == "compatible_prints") {
        auto* compatible_values = m_config->option<ConfigOptionStrings>(opt_key);
        if (compatible_values && compatible_values->values.empty()) {
            sys_page = false; // Empty value should NOT be treated as a system value
        }
    } else if (sys_page) {
        sys_page = (opt->second & osSystemValue) != 0;
    }

    modified_page |= (opt->second & osInitValue) == 0;

    //if (sys_page) sys_page = (opt->second & osSystemValue) != 0;
    //modified_page |= (opt->second & osInitValue) == 0;
}

// Edge: how many settings of the page are changed, those that give its title the changed colour (update_changed_tree_ui()):
// in a preset those that differ from the saved one, on an object, part, layer range or plate its own values (the colour's
// flags hold what the plate sets for its objects too: not theirs, not counted). As for the colour, a setting the view mode or a condition hides counts too, and one that is no option of the page's groups (a row
// with a widget of its own) does not.
int Tab::changed_settings_count(const Page& page) const
{
    std::vector<std::string> keys;
    for (const auto& group : page.m_optgroups)
        for (const auto& kvp : group->opt_map())
            keys.push_back(kvp.first);
    if (page.title() == "General")
        keys.insert(keys.end(), {"extruders_count", "printable_area"});
    if (page.title() == "Dependencies" && m_type != Preset::TYPE_PRINTER) {
        if (m_type == Preset::TYPE_FILAMENT || m_type == Preset::TYPE_SLA_MATERIAL)
            keys.push_back("compatible_prints");
        keys.push_back("compatible_printers");
    }
    return count_changed_settings(keys);
}

int Tab::count_changed_settings(const std::vector<std::string>& keys) const
{
    return TabWrapLayout::count_changes(keys, m_options_list, m_type < Preset::TYPE_COUNT ? osInitValue : osSystemValue, own_settings());
}

void Tab::update_changed_tree_ui()
{
    if (m_active_page != nullptr)
        for (const ConfigOptionsGroupShp& group : m_active_page->m_optgroups)
            group->update_fold_title();
    if (m_options_list.empty()) {
        if (m_type == Preset::Type::TYPE_PLATE) {
            for (auto page : m_pages) {
                page->m_is_nonsys_values = false;
            }
        }
        for (const auto& page : m_pages)
            page->m_changed_count = 0;
        for (unsigned int i = 0; i < m_tabctrl->GetCount(); ++i)
            m_tabctrl->SetItemChanges(i, 0);
        return;
    }
    auto cur_item = m_tabctrl->GetFirstVisibleItem();
    if (cur_item < 0 || !m_tabctrl->IsVisible(cur_item))
        return;

    auto selected_item = m_tabctrl->GetSelection();
    auto selection = selected_item >= 0 ? m_tabctrl->GetItemText(selected_item) : "";

    while (cur_item >= 0) {
        auto title = m_tabctrl->GetItemText(cur_item);
        for (auto page : m_pages)
        {
            if (translate_category(page->title(), m_type) != title)
                continue;
            bool sys_page = true;
            bool modified_page = false;
            if (page->title() == "General") {
                std::initializer_list<const char*> optional_keys{ "extruders_count", "printable_area" };
                for (auto &opt_key : optional_keys) {
                    get_sys_and_mod_flags(opt_key, sys_page, modified_page);
                }
            }
            if (page->title() == "Dependencies") {
                if (m_type == Slic3r::Preset::TYPE_PRINTER) {
                    sys_page = m_presets->get_selected_preset_parent() != nullptr;
                    modified_page = false;
                } else {
                    if (m_type == Slic3r::Preset::TYPE_FILAMENT || m_type == Slic3r::Preset::TYPE_SLA_MATERIAL)
                        get_sys_and_mod_flags("compatible_prints", sys_page, modified_page);
                    get_sys_and_mod_flags("compatible_printers", sys_page, modified_page);
                }
            }
            for (auto group : page->m_optgroups)
            {
                if (!sys_page && modified_page)
                    break;
                for (const auto &kvp : group->opt_map()) {
                    const std::string& opt_key = kvp.first;
                    get_sys_and_mod_flags(opt_key, sys_page, modified_page);
                }
            }

            const wxColor *clr = sys_page ? (m_is_default_preset ? &m_default_text_clr : &m_sys_label_clr) :
                                 (modified_page || m_type >= Preset::TYPE_COUNT) ? &m_modified_label_clr : &m_default_text_clr;

            if (page->set_item_colour(clr))
                m_tabctrl->SetItemTextColour(cur_item, clr == &m_modified_label_clr ? *clr : StateColor(
                        std::make_pair(0x6B6B6C, (int) StateColor::NotChecked),
                        std::make_pair(*clr, (int) StateColor::Normal)));

            page->m_is_nonsys_values = !sys_page;
            page->m_is_modified_values = modified_page;
            page->m_changed_count = changed_settings_count(*page);
            m_tabctrl->SetItemChanges(cur_item, page->m_changed_count);

            if (selection == title) {
                m_is_nonsys_values = page->m_is_nonsys_values;
                m_is_modified_values = page->m_is_modified_values;
            }
            break;
        }
        auto next_item = m_tabctrl->GetNextVisible(cur_item);
        cur_item = next_item;
    }
}

void Tab::update_undo_buttons()
{
    // BBS: restore all pages in preset
    m_undo_btn->        SetBitmap_(m_presets->get_edited_preset().is_dirty ? m_bmp_value_revert: m_bmp_white_bullet);
    //m_undo_to_sys_btn-> SetBitmap_(m_is_nonsys_values   ? *m_bmp_non_system : m_bmp_value_lock);

    m_undo_btn->SetToolTip(m_presets->get_edited_preset().is_dirty ? _L("Click to reset all settings to the last saved preset.") : m_ttg_white_bullet);
    //m_undo_to_sys_btn->SetToolTip(m_is_nonsys_values ? *m_ttg_non_system : m_ttg_value_lock);
}

void Tab::on_roll_back_value(const bool to_sys /*= true*/)
{
    // BBS: restore all pages in preset
    // if (!m_active_page) return;

    int os;
    if (to_sys)	{
        if (!m_is_nonsys_values) return;
        os = osSystemValue;
    }
    else {
        // BBS: restore all pages in preset
        if (!m_presets->get_edited_preset().is_dirty) return;
        os = osInitValue;
    }

    m_postpone_update_ui = true;

    // The Process tab's "Frequent" page has copies only: their settings are reset on their own pages.
    const auto only_copies = [this](const Page* page) { return m_type == Preset::TYPE_PRINT && page != nullptr && page->view_key == CustomViewSets::frequent_page; };

    // BBS: restore all preset
    for (auto page : m_pages)
    for (auto group : only_copies(page.get()) ? std::vector<ConfigOptionsGroupShp>() : page->m_optgroups) {
        if (group->title == "Capabilities") {
            if ((m_options_list["extruders_count"] & os) == 0)
                to_sys ? group->back_to_sys_value("extruders_count") : group->back_to_initial_value("extruders_count");
        }
        if (group->title == "Size and coordinates") {
            if ((m_options_list["printable_area"] & os) == 0) {
                to_sys ? group->back_to_sys_value("printable_area") : group->back_to_initial_value("printable_area");
                load_key_value("printable_area", true/*some value*/, true);
            }
        }
        if (group->title == "Profile dependencies") {
            if (m_type != Preset::TYPE_PRINTER && (m_options_list["compatible_printers"] & os) == 0) {
                to_sys ? group->back_to_sys_value("compatible_printers") : group->back_to_initial_value("compatible_printers");
                load_key_value("compatible_printers", true/*some value*/, true);
            }
            if ((m_type == Preset::TYPE_FILAMENT || m_type == Preset::TYPE_SLA_MATERIAL) && (m_options_list["compatible_prints"] & os) == 0) {
                to_sys ? group->back_to_sys_value("compatible_prints") : group->back_to_initial_value("compatible_prints");
                load_key_value("compatible_prints", true/*some value*/, true);
            }
        }
        for (const auto &kvp : group->opt_map()) {
            const std::string& opt_key = kvp.first;
            if ((m_options_list[opt_key] & os) == 0)
                to_sys ? group->back_to_sys_value(opt_key) : group->back_to_initial_value(opt_key);
        }
    }

    // BBS: restore all pages in preset
    m_presets->discard_current_changes();

    m_postpone_update_ui = false;

    if (only_copies(m_active_page))
        reload_config();

    // When all values are rolled, then we have to update whole tab in respect to the reverted values
    update();
    if (m_active_page)
        m_active_page->update_visibility(view_filter(), true);

    // BBS: restore all pages in preset, update_dirty also update combobox
    update_dirty();

    if (m_compatible_printers.checkbox) {
        bool is_empty = m_config->option<ConfigOptionStrings>("compatible_printers")->values.empty();
        m_compatible_printers.checkbox->SetValue(is_empty);
        is_empty ? m_compatible_printers.btn->Disable() : m_compatible_printers.btn->Enable();
    }
    if (m_compatible_prints.checkbox) {
        bool is_empty = m_config->option<ConfigOptionStrings>("compatible_prints")->values.empty();
        m_compatible_prints.checkbox->SetValue(is_empty);
        is_empty ? m_compatible_prints.btn->Disable() : m_compatible_prints.btn->Enable();
    }

    m_page_view->GetParent()->Layout();
}

// Update the combo box label of the selected preset based on its "dirty" state,
// comparing the selected preset config with $self->{config}.
void Tab::update_dirty()
{
    if (m_postpone_update_ui)
        return;

    if (m_presets_choice) {
        m_presets_choice->update_dirty();
        on_presets_changed();
    } else {
        m_presets->update_dirty();
    }
    update_changed_ui();
}

void Tab::update_tab_ui(bool update_plater_presets)
{
    if (m_presets_choice) {
        m_presets_choice->update();
        update_btns_enabling();
        if (update_plater_presets)
            on_presets_changed();
    }
}

// Load a provied DynamicConfig into the tab, modifying the active preset.
// This could be used for example by setting a Wipe Tower position by interactive manipulation in the 3D view.
void Tab::load_config(const DynamicPrintConfig& config)
{
    bool modified = 0;
    for(auto opt_key : m_config->diff(config)) {
        m_config->set_key_value(opt_key, config.option(opt_key)->clone());
        modified = 1;
    }
    if (modified) {
        update_dirty();
        //# Initialize UI components with the config values.
        reload_config();
        update();
    }
}

// Reload current $self->{config} (aka $self->{presets}->edited_preset->config) into the UI fields.
void Tab::reload_config()
{
    if (m_active_page)
        m_active_page->reload_config();
}

void Tab::update_mode()
{
    m_mode = wxGetApp().get_mode();

    //BBS: GUI refactor
    // update mode for ModeSizer
    //if (m_mode_sizer)
    //    m_mode_sizer->SetMode(m_mode);

    if (m_mode_view)
        m_mode_view->update_from_app();
    update_frequent_page();
    // A view change starts the "shown anyway" set afresh.
    refresh_view_printer_flag();
    m_view_exceptions = compute_view_exceptions();
    m_view_unsaved    = compute_view_unsaved();

    update_visibility();

    update_changed_tree_ui();
}

ViewFilter Tab::view_filter() const
{
    ViewFilter filter = view_filter_for_level(m_mode);
    filter.view       = wxGetApp().get_settings_view();
    if (!m_custom_view_ignored)
        filter.custom = custom_view_sets();
    if (filter.keyed()) {
        filter.bbl_printer = m_view_bbl_printer;
        filter.changed     = &m_view_exceptions;
        filter.unsaved     = &m_view_unsaved;
        filter.revealed    = &wxGetApp().settings_view_revealed();
    }
    return filter;
}

void Tab::refresh_view_printer_flag()
{
    m_view_bbl_printer = wxGetApp().get_settings_view() == SettingsView::Bambu && m_preset_bundle != nullptr &&
                         m_preset_bundle->is_bbl_vendor();
}

bool Tab::view_has_exceptions() const
{
    if (wxGetApp().get_settings_view() == SettingsView::Bambu)
        return true;
    const CustomViewSets* sets = custom_view_sets();
    return sets != nullptr && !sets->empty();
}

std::set<std::string> Tab::compute_view_unsaved()
{
    const CustomViewSets* sets = custom_view_sets();
    return sets != nullptr && !sets->empty() ? settings_not_saved() : std::set<std::string>();
}

std::set<std::string> Tab::settings_not_saved() const
{
    std::set<std::string> keys;
    // An object's own settings are saved with the project: only a preset has a saved state to differ from.
    if (dynamic_cast<const TabPrintModel*>(this) == nullptr)
        for (const auto& [key, status] : m_options_list)
            if ((status & osInitValue) == 0)
                keys.insert(SettingsViewKeys::base_key(key));
    return keys;
}

std::set<std::string> Tab::compute_view_exceptions()
{
    return view_has_exceptions() ? settings_off_system_preset() : std::set<std::string>();
}

std::set<std::string> Tab::settings_off_system_preset()
{
    std::set<std::string> keys;
    if (m_presets == nullptr || m_config == nullptr)
        return keys;
    if (dynamic_cast<TabPrintModel*>(this) == nullptr && settings_view_reference(*m_presets) == nullptr) {
        // No system preset to compare with (a root user preset, or an imported preset without "inherits"):
        // the option defaults (design rule B).
        keys = options_differing_from_defaults(*m_config);
    } else {
        // Rule A: exactly the options whose undo-to-system arrow is active (update_changed_ui: flow-variant
        // and per-nozzle slots, the extruder count, a model tab's object overrides).
        for (const auto& [key, status] : m_options_list)
            if ((status & osSystemValue) == 0)
                keys.insert(SettingsViewKeys::base_key(key));
    }
    add_view_exceptions(keys);
    return keys;
}

void Tab::update_view_exceptions()
{
    if (!view_has_exceptions())
        return;
    const size_t before = m_view_exceptions.size();
    m_view_exceptions.merge(compute_view_exceptions());
    m_view_unsaved.merge(compute_view_unsaved());
    // Custom view: a page may show for one changed setting only. It goes when another preset has none.
    const bool changed = custom_view_sets() != nullptr ?
                             m_view_exceptions != m_view_exceptions_shown.first || m_view_unsaved != m_view_exceptions_shown.second :
                             m_view_exceptions.size() != before;
    // A key newly outside the system preset appears at once; a key reset to the system value stays (sticky)
    // until the page is rebuilt.
    if (changed && !m_view_refresh_pending) {
        m_view_refresh_pending = true;
        wxTheApp->CallAfter([this]() {
            m_view_refresh_pending = false;
            if (parent() != nullptr && m_completed)
                update_visibility();
        });
    }
}

void Tab::update_visibility()
{
    Freeze(); // There is needed Freeze/Thaw to avoid a flashing after Show/Layout

    auto update_pages = [this]() {
        const ViewFilter filter = view_filter();
        bool             any    = false;
        for (auto page : m_pages) {
            page->update_visibility(filter, page.get() == m_active_page);
            any = page->get_show() || any;
        }
        return any;
    };
    m_custom_view_ignored = false;
    if (custom_view_sets() != nullptr)
        m_view_exceptions_shown = {m_view_exceptions, m_view_unsaved};
    if (!update_pages() && !m_pages.empty() && custom_view_sets() != nullptr) {
        // Nothing left (a layout made on another tab or by hand): the base view, with a word on it under the page.
        m_custom_view_ignored = true;
        update_pages();
    }
    rebuild_page_tree();

    if (m_type == Preset::TYPE_SLA_PRINT)
        update_description_lines();

    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();
    Thaw();
}

void Tab::size_top_row()
{
    m_top_sizer->SetMinSize(-1, in_sidebar() ? SidebarProps::RowHeight(this) : 3 * m_em_unit);
    if (wxSizerItem *item = m_main_sizer->GetItem(m_top_panel))
        item->SetBorder(in_sidebar() ? FromDIP(SidebarLayout::ROW_GAP) : m_em_unit);
    if (m_presets_choice && in_sidebar()) {
        const int row_h = SidebarProps::RowHeight(this);
        m_presets_choice->SetMinSize(wxSize(m_presets_choice->GetMinWidth(), row_h));
        m_presets_choice->SetSize(m_presets_choice->GetSize().x, row_h);
    }
}

void Tab::msw_rescale()
{
    m_em_unit = em_unit(m_parent);

    //BBS: GUI refactor
    //if (m_mode_sizer)
    //    m_mode_sizer->msw_rescale();
    if (m_presets_choice)
        m_presets_choice->msw_rescale();
    size_top_row(); // after the preset box, which goes back to its own height

    m_tabctrl->SetMinSize(wxSize(20 * m_em_unit, -1));

    // rescale buttons and cached bitmaps
    for (const auto btn : m_scaled_buttons)
        btn->msw_rescale();
    for (const auto bmp : m_scaled_bitmaps)
        bmp->msw_rescale();

    if (m_mode_view)
        m_mode_view->msw_rescale();

    if (m_detach_preset_btn)
        m_detach_preset_btn->msw_rescale();

    // rescale icons for tree_ctrl
    for (ScalableBitmap& bmp : m_scaled_icons_list)
        bmp.msw_rescale();
    // recreate and set new ImageList for tree_ctrl
    m_icons->RemoveAll();
    m_icons = new wxImageList(m_scaled_icons_list.front().bmp().GetWidth(), m_scaled_icons_list.front().bmp().GetHeight(), false);
    for (ScalableBitmap& bmp : m_scaled_icons_list)
        //m_icons->Add(bmp.bmp());
    m_tabctrl->AssignImageList(m_icons);

    // rescale options_groups
    if (m_active_page)
        m_active_page->msw_rescale();

    m_tabctrl->Rescale();

    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();
}

void Tab::sys_color_changed()
{
    if (m_presets_choice)
        m_presets_choice->sys_color_changed();
    size_top_row();

    // update buttons and cached bitmaps
    for (const auto btn : m_scaled_buttons)
        btn->msw_rescale();
    for (const auto bmp : m_scaled_bitmaps)
        bmp->msw_rescale();
    if (m_detach_preset_btn)
        m_detach_preset_btn->msw_rescale();

    // update icons for tree_ctrl
    for (ScalableBitmap& bmp : m_scaled_icons_list)
        bmp.msw_rescale();
    // recreate and set new ImageList for tree_ctrl
    m_icons->RemoveAll();
    m_icons = new wxImageList(m_scaled_icons_list.front().bmp().GetWidth(), m_scaled_icons_list.front().bmp().GetHeight(), false);
    for (ScalableBitmap& bmp : m_scaled_icons_list)
        //m_icons->Add(bmp.bmp());
    m_tabctrl->AssignImageList(m_icons);
    m_tabctrl->Rescale(); // another theme's font may need other widths

    // Colors for ui "decoration"
    update_label_colours();
#ifdef _WIN32
    wxWindowUpdateLocker noUpdates(this);
    //BBS: GUI refactor
    //if (m_mode_sizer)
    //    m_mode_sizer->msw_rescale();
    wxGetApp().UpdateDarkUI(this);
    wxGetApp().UpdateDarkUI(m_tabctrl);
#endif
    update_changed_tree_ui();

    // update options_groups
    if (m_active_page)
        m_active_page->sys_color_changed();

    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();
}

Field* Tab::get_field(const t_config_option_key& opt_key, int opt_index/* = -1*/) const
{
    return m_active_page ? m_active_page->get_field(opt_key, opt_index) : nullptr;
}

Line* Tab::get_line(const t_config_option_key& opt_key)
{
    return m_active_page ? m_active_page->get_line(opt_key) : nullptr;
}

std::pair<OG_CustomCtrl*, bool*> Tab::get_custom_ctrl_with_blinking_ptr(const t_config_option_key& opt_key, int opt_index/* = -1*/)
{
    if (!m_active_page)
        return {nullptr, nullptr};

    std::pair<OG_CustomCtrl*, bool*> ret = {nullptr, nullptr};

    for (auto opt_group : m_active_page->m_optgroups) {
        ret = opt_group->get_custom_ctrl_with_blinking_ptr(opt_key, opt_index);
        if (ret.first && ret.second)
            break;
    }
    return ret;
}

Field* Tab::get_field(const t_config_option_key& opt_key, Page** selected_page, int opt_index/* = -1*/)
{
    Field* field = nullptr;
    for (auto page : m_pages) {
        field = page->get_field(opt_key, opt_index);
        if (field != nullptr) {
            *selected_page = page.get();
            return field;
        }
    }
    return field;
}

void Tab::toggle_option(const std::string& opt_key, bool toggle, int opt_index/* = -1*/)
{
    if (!m_active_page)
        return;
    Field* field = m_active_page->get_field(opt_key, opt_index);
    if (field)
        field->toggle(toggle);
}

void Tab::toggle_line(const std::string &opt_key, bool toggle)
{
    if (!m_active_page) return;
    Line *line = m_active_page->get_line(opt_key);
    if (line) line->toggle_visible = toggle;
};

void Tab::set_option_label(const std::string &opt_key, const wxString &label)
{
    if (!m_active_page) return;
    Line *line = m_active_page->get_line(opt_key);
    if (line) line->set_label(label);
}

void Tab::set_grey_note(const std::string &opt_key, const wxString &note)
{
    if (!m_active_page) return;
    Line *line = m_active_page->get_line(opt_key);
    if (line) line->grey_note = note;
}

// To be called by custom widgets, load a value into a config,
// update the preset selection boxes (the dirty flags)
// If value is saved before calling this function, put saved_value = true,
// and value can be some random value because in this case it will not been used
void Tab::load_key_value(const std::string& opt_key, const boost::any& value, bool saved_value /*= false*/)
{
    if (!saved_value) change_opt_value(*m_config, opt_key, value);
    // Mark the print & filament enabled if they are compatible with the currently selected preset.
    if (opt_key == "compatible_printers" || opt_key == "compatible_prints") {
        // Don't select another profile if this profile happens to become incompatible.
        m_preset_bundle->update_compatible(PresetSelectCompatibleType::Never);
    }
    if (m_presets_choice)
        m_presets_choice->update_dirty();
    on_presets_changed();
    update();
}

static wxString support_combo_value_for_config(const DynamicPrintConfig &config, bool is_fff)
{
    const std::string support         = is_fff ? "enable_support"                 : "supports_enable";
    const std::string buildplate_only = is_fff ? "support_on_build_plate_only" : "support_buildplate_only";

    // BBS
#if 0
    return
        ! config.opt_bool(support) ?
            _("None") :
            (is_fff && !config.opt_bool("support_material_auto")) ?
                _("For support enforcers only") :
                (config.opt_bool(buildplate_only) ? _("Support on build plate only") :
                                                    _("Everywhere"));
#else
    if (config.opt_bool(support)) {
         return (config.opt_bool(buildplate_only) ? _("Support on build plate only") : _("Everywhere"));
    } else {
        return _("For support enforcers only");
    }
#endif
}

static wxString pad_combo_value_for_config(const DynamicPrintConfig &config)
{
    return config.opt_bool("pad_enable") ? (config.opt_bool("pad_around_object") ? _("Around object") : _("Below object")) : _("None");
}

void Tab::on_value_change(const std::string& opt_key, const boost::any& value)
{
    // Per-nozzle process P5: an edit while the filament tab shows a nozzle size is that size's value.
    if (on_nozzle_size_value_change(opt_key))
        return;
    if (m_config != nullptr)
        maybe_dual_write_flow_variant(opt_key);
    // Per-nozzle process P8: while a tool is shown, a plate-wide setting is the Plate's (shared by every tool), and the tool's
    // own changes are kept in the project.
    if (m_type == Preset::TYPE_PRINT && m_preset_bundle != nullptr && m_preset_bundle->nozzle_tool_view() >= 0) {
        const std::string key = opt_key.substr(0, opt_key.find('#'));
        if (is_plate_process_option(key))
            m_preset_bundle->nozzle_tool_view_plate_key_changed(key);
        m_preset_bundle->nozzle_tool_view_sync();
    }

    if (wxGetApp().plater() == nullptr) {
        return;
    }
    if (m_config == nullptr) {
        return;
    }

#ifdef EDGE_PYTHON_PLUGINS
    // A plugin picker changed (e.g. slicing_pipeline_plugin): keep this preset's "plugins" manifest
    // in step now, so slicing without saving finds the resolved "name;uuid;capability" reference.
    // Also drop override entries for a capability the change stopped naming, so a saved preset
    // never carries configuration for a plugin it no longer uses, and tell the Configure button
    // (a separate field with its own copy of the value). As Orca 2.5's Tab::on_value_change.
    if (const ConfigOptionDef* opt_def = m_config->def()->get(opt_key); opt_def != nullptr && opt_def->is_plugin_backed()) {
        m_config->update_plugin_manifest();
        const std::string overrides_key = Preset::plugin_overrides_key(m_type);
        if (m_config->has(overrides_key) && prune_stale_plugin_overrides(*m_config, overrides_key)) {
            if (Field* overrides_field = get_field(overrides_key))
                overrides_field->set_value(boost::any(m_config->opt_string(overrides_key)), false);
        }
    }
#endif

    // EdgeSlicer, Fine detail (D1): choosing Balanced / Fine text writes its values into the raw keys, editing a raw
    // key under a named level makes it Custom (FineDetail::changes_for_edit). Through ConfigManipulation::apply(), so
    // object and modifier settings (TabPrintModel::reload_config) store the written keys too.
    if (dynamic_cast<TabPrint*>(this) != nullptr && m_config->has("fine_detail")) {
        const DynamicPrintConfig changes = FineDetail::changes_for_edit(*m_config, opt_key);
        if (!changes.empty()) {
            DynamicPrintConfig new_conf = *m_config;
            new_conf.apply(changes);
            m_config_manipulation.apply(m_config, &new_conf);
        }
    }

    // Resin wells: a stored depth of 0 is from when it meant off; choosing a mode shows the depth it is cut with.
    if (opt_key == "resin_well_mode" && dynamic_cast<TabPrint*>(this) != nullptr && m_config->opt_int("resin_rim_layers") <= 0 &&
        m_config->opt_enum<ResinWellMode>("resin_well_mode") != ResinWellMode::Off) {
        DynamicPrintConfig new_conf = *m_config;
        new_conf.set_key_value("resin_rim_layers", new ConfigOptionInt(ResinWells::DEFAULT_DEPTH));
        m_config_manipulation.apply(m_config, &new_conf);
    }

    if (opt_key == "gcode_flavor" && m_type == Preset::TYPE_PRINTER) {
        if (auto printer_tab = dynamic_cast<TabPrinter*>(this))
            printer_tab->on_gcode_flavor_changed();
    }
    if (opt_key == "bed_leveling_tool" && m_type == Preset::TYPE_PRINTER) {
        if (auto printer_tab = dynamic_cast<TabPrinter*>(this))
            printer_tab->on_bed_leveling_tool_changed();
    }

    if (opt_key == "compatible_prints")
        this->compatible_widget_reload(m_compatible_prints);
    if (opt_key == "compatible_printers")
        this->compatible_widget_reload(m_compatible_printers);

    const bool is_fff = supports_printer_technology(ptFFF);
    ConfigOptionsGroup* og_freq_chng_params = wxGetApp().sidebar().og_freq_chng_params(is_fff);
    //BBS: GUI refactor
    if (og_freq_chng_params) {
        if (opt_key == "sparse_infill_density" || opt_key == "pad_enable")
        {
            boost::any val = og_freq_chng_params->get_config_value(*m_config, opt_key);
            og_freq_chng_params->set_value(opt_key, val);
        }

        if (opt_key == "pad_around_object") {
            for (PageShp& pg : m_pages) {
                Field* fld = pg->get_field(opt_key); /// !!! ysFIXME ????
                if (fld) fld->set_value(value, false);
            }
        }

        if (is_fff ?
            (opt_key == "enable_support" || opt_key == "support_type" || opt_key == "support_on_build_plate_only") :
            (opt_key == "supports_enable" || opt_key == "support_buildplate_only"))
            og_freq_chng_params->set_value("support", support_combo_value_for_config(*m_config, is_fff));

        if (!is_fff && (opt_key == "pad_enable" || opt_key == "pad_around_object"))
            og_freq_chng_params->set_value("pad", pad_combo_value_for_config(*m_config));

        if (opt_key == "brim_width")
        {
            bool val = m_config->opt_float("brim_width") > 0.0 ? true : false;
            og_freq_chng_params->set_value("brim", val);
        }
    }

    if (opt_key == "single_extruder_multi_material" || opt_key == "extruders_count" )
        update_wiping_button_visibility();


    if (opt_key == "pellet_flow_coefficient")
    {
        double double_value = Preset::convert_pellet_flow_to_filament_diameter(boost::any_cast<double>(value));
        m_config->set_key_value("filament_diameter", new ConfigOptionFloats{double_value});
	}

    if (opt_key == "filament_diameter") {
        double double_value = Preset::convert_filament_diameter_to_pellet_flow(boost::any_cast<double>(value));
        m_config->set_key_value("pellet_flow_coefficient", new ConfigOptionFloats{double_value});
    }


    if (opt_key == "single_extruder_multi_material"  ){
        const auto bSEMM = m_config->opt_bool("single_extruder_multi_material");
        wxGetApp().sidebar().show_SEMM_buttons(bSEMM);
        wxGetApp().get_tab(Preset::TYPE_PRINT)->update();
    }

    // Orca #12781: the Process tab's WipeTower2-only options follow wipe_tower_type too.
    if(opt_key == "purge_in_prime_tower" || opt_key == "wipe_tower_type")
        wxGetApp().get_tab(Preset::TYPE_PRINT)->update();

    // A setting that only works through a placeholder in the machine G-code (GCode/RequiredPlaceholders.hpp), e.g.
    // the Type 1 tower, whose flush reaches the nozzle through the change filament G-code's {flush_length}. Say so
    // when this printer's G-code lacks it. Informational only: the choice stands. The bed leveling tool row has its
    // own prompt (on_bed_leveling_tool_changed), which can also update the start G-code.
    if (m_type == Preset::TYPE_PRINTER) {
        for (const RequiredPlaceholders::Rule &rule : RequiredPlaceholders::rules()) {
            if (rule.own_prompt || opt_key != rule.setting || !RequiredPlaceholders::is_missing(rule, *m_config, true))
                continue;
            const ConfigOptionDef *setting_def = print_config_def.get(rule.setting);
            const ConfigOptionDef *gcode_def   = print_config_def.get(rule.gcode_key);
            MessageDialog(wxGetApp().plater(),
                          format_wxstr(_L("%1%: this printer's %2% does not use the %3% placeholder, so %4%."),
                                       _(setting_def->label), _(gcode_def->label), rule.placeholder, _(rule.effect)) +
                              "\n\n" +
                              _L("Add the placeholder to that G-code, or compare it with the system printer's in Machine G-code "
                                 "(Compare with system, and Review update when one is offered)."),
                          _(setting_def->label), wxICON_WARNING | wxOK)
                .ShowModal();
        }
    }

    if (m_type == Preset::TYPE_PRINT && opt_key == "dithering_local_z_mode") {
        const bool local_z_enabled = boost::any_cast<bool>(value);
        DynamicPrintConfig new_conf = *m_config;
        bool dependent_config_changed = false;
        DynamicPrintConfig &project_cfg = wxGetApp().preset_bundle->project_config;

        auto set_print_bool = [this, &new_conf, &dependent_config_changed](const char *key, bool enabled) {
            if (!m_config->has(key) || m_config->option(key) == nullptr || m_config->opt_bool(key) == enabled)
                return;
            new_conf.set_key_value(key, new ConfigOptionBool(enabled));
            dependent_config_changed = true;
        };
        auto set_project_bool = [&project_cfg](const char *key, bool enabled) {
            project_cfg.set_key_value(key, new ConfigOptionBool(enabled));
        };

        if (local_z_enabled) {
            set_print_bool("dithering_local_z_infill", true);
        } else {
            set_print_bool("dithering_local_z_whole_objects", false);
            set_print_bool("dithering_local_z_infill", false);
            set_project_bool("dithering_local_z_direct_multicolor", false);
        }

        if (dependent_config_changed)
            m_config_manipulation.apply(m_config, &new_conf);

        if (new_conf.has("dithering_local_z_whole_objects"))
            set_project_bool("dithering_local_z_whole_objects", new_conf.opt_bool("dithering_local_z_whole_objects"));
        if (new_conf.has("dithering_local_z_infill"))
            set_project_bool("dithering_local_z_infill", new_conf.opt_bool("dithering_local_z_infill"));

        // Advisory: enabling Subdivide Mix Layer with a layer height at or below 0.1 mm
        // risks subdividing below the printer's supported range. Uses the same
        // RichMessageDialog control as the other batch-match prompts (e.g. "No model
        // detected") so the warning reads as the same dialog family.
        if (local_z_enabled && m_config->has("layer_height") &&
            m_config->opt_float("layer_height") <= 0.1 + EPSILON) {
            RichMessageDialog dlg(wxGetApp().plater(),
                _L("The current layer height is 0.1 mm or below. Enabling Subdivide Mixing Layers may cause the subdivided layer height to fall outside the printer's supported range. This could affect print quality."),
                _L("Configuration Conflict"), wxOK);
            dlg.ShowModal();
        }

        if (auto* plater = wxGetApp().plater())
            plater->notify_vhl_dithering_conflict(local_z_enabled);
    }

    // The purge mode greys the filament tab's prime volumes (Saving) and swaps its flush temperature line (Fast).
    if (opt_key == "prime_volume_mode" && m_type == Preset::TYPE_PRINT)
        if (Tab *filament_tab = wxGetApp().get_tab(Preset::TYPE_FILAMENT); filament_tab != nullptr && filament_tab->completed())
            filament_tab->toggle_options();

    if (opt_key == "enable_prime_tower") {
        auto timelapse_type = m_config->option<ConfigOptionEnum<TimelapseType>>("timelapse_type");
        bool timelapse_enabled = timelapse_type->value == TimelapseType::tlSmooth;
        if (!boost::any_cast<bool>(value) && timelapse_enabled) {
            MessageDialog dlg(wxGetApp().plater(), _L("A prime tower is required for smooth timelapse. There may be flaws on the model without prime tower. Are you sure you want to disable prime tower?"),
                              _L("Warning"), wxICON_WARNING | wxYES | wxNO);
            if (dlg.ShowModal() == wxID_NO) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
                m_config_manipulation.apply(m_config, &new_conf);
            }
            wxGetApp().plater()->update();
        }
        bool is_precise_z_height = m_config->option<ConfigOptionBool>("precise_z_height")->value;
        if (boost::any_cast<bool>(value) && is_precise_z_height) {
            MessageDialog dlg(wxGetApp().plater(), _L("Enabling both precise Z height and the prime tower may cause the size of prime tower to increase. Do you still want to enable?"),
                _L("Warning"), wxICON_WARNING | wxYES | wxNO);
            if (dlg.ShowModal() == wxID_NO) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("enable_prime_tower", new ConfigOptionBool(false));
                m_config_manipulation.apply(m_config, &new_conf);
            }
            wxGetApp().plater()->update();
        }
        update_wiping_button_visibility();
    }

    if (opt_key == "single_extruder_multi_material"  ){
        const auto bSEMM = m_config->opt_bool("single_extruder_multi_material");
        wxGetApp().sidebar().show_SEMM_buttons(bSEMM);
        wxGetApp().get_tab(Preset::TYPE_PRINT)->update();
    }

    // Orca #12781: the Process tab's WipeTower2-only options follow wipe_tower_type too.
    if(opt_key == "purge_in_prime_tower" || opt_key == "wipe_tower_type")
        wxGetApp().get_tab(Preset::TYPE_PRINT)->update();


    if (opt_key == "enable_prime_tower") {
        auto timelapse_type = m_config->option<ConfigOptionEnum<TimelapseType>>("timelapse_type");
        bool timelapse_enabled = timelapse_type->value == TimelapseType::tlSmooth;
        if (!boost::any_cast<bool>(value) && timelapse_enabled) {
            MessageDialog dlg(wxGetApp().plater(), _L("A prime tower is required for smooth timelapse. There may be flaws on the model without prime tower. Are you sure you want to disable prime tower?"),
                              _L("Warning"), wxICON_WARNING | wxYES | wxNO);
            if (dlg.ShowModal() == wxID_NO) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
                m_config_manipulation.apply(m_config, &new_conf);
            }
            wxGetApp().plater()->update();
        }
        update_wiping_button_visibility();
    }

    // reload scene to update timelapse wipe tower
    if (opt_key == "timelapse_type") {
        // Smooth timelapse parks the nozzle on the prime tower every layer, so it needs a tower on
        // every layer. That is exactly what "No sparse layers" removes, and with both on the tower is
        // planned full height and then dropped on emission. Drop "No sparse layers" and tell the user.
        if (boost::any_cast<int>(value) == (int) TimelapseType::tlSmooth && m_config->opt_bool("wipe_tower_no_sparse_layers")) {
            MessageDialog dlg(wxGetApp().plater(),
                              _L("Smooth timelapse needs a prime tower on every layer, which is not compatible with \"No sparse layers\". "
                                 "\"No sparse layers\" has been turned off."),
                              _L("Warning"), wxICON_WARNING | wxOK);
            dlg.ShowModal();
            DynamicPrintConfig new_conf = *m_config;
            new_conf.set_key_value("wipe_tower_no_sparse_layers", new ConfigOptionBool(false));
            m_config_manipulation.apply(m_config, &new_conf);
        }

        bool wipe_tower_enabled = m_config->option<ConfigOptionBool>("enable_prime_tower")->value;
        if (!wipe_tower_enabled && boost::any_cast<int>(value) == (int)TimelapseType::tlSmooth) {
            MessageDialog dlg(wxGetApp().plater(), _L("A prime tower is required for smooth timelapse. There may be flaws on the model without prime tower. Do you want to enable prime tower?"),
                              _L("Warning"), wxICON_WARNING | wxYES | wxNO);
            if (dlg.ShowModal() == wxID_YES) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
                m_config_manipulation.apply(m_config, &new_conf);
                wxGetApp().plater()->update();
            }
        } else {
            wxGetApp().plater()->update();
        }
    }

    // Mirror of the timelapse_type branch above: enabling "No sparse layers" while smooth timelapse
    // is active would leave the tower on every layer anyway, so fall back to traditional timelapse.
    if (opt_key == "wipe_tower_no_sparse_layers" && boost::any_cast<bool>(value)) {
        auto timelapse_type = m_config->option<ConfigOptionEnum<TimelapseType>>("timelapse_type");
        if (timelapse_type && timelapse_type->value == TimelapseType::tlSmooth) {
            MessageDialog dlg(wxGetApp().plater(),
                              _L("\"No sparse layers\" is not compatible with smooth timelapse, which needs a prime tower on every layer. "
                                 "Timelapse has been switched to traditional mode."),
                              _L("Warning"), wxICON_WARNING | wxOK);
            dlg.ShowModal();
            DynamicPrintConfig new_conf = *m_config;
            new_conf.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(TimelapseType::tlTraditional));
            m_config_manipulation.apply(m_config, &new_conf);
            wxGetApp().plater()->update();
        }
    }

    if (opt_key == "print_sequence" && m_config->opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByObject) {
        auto printer_structure_opt = wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<PrinterStructure>>("printer_structure");
        if (printer_structure_opt && printer_structure_opt->value == PrinterStructure::psI3) {
            wxString msg_text = _(L("Timelapse is not supported because Print sequence is set to \"By object\"."));
            msg_text += "\n\n" + _(L("Still print by object?"));

            MessageDialog dialog(wxGetApp().plater(), msg_text, "", wxICON_WARNING | wxYES | wxNO);
            auto          answer = dialog.ShowModal();
            if (answer == wxID_NO) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByLayer));
                m_config_manipulation.apply(m_config, &new_conf);
                wxGetApp().plater()->update();
            }
        }
    }

    // BBS set support style to default when support type changes
    // Orca: do this only in simple mode
    if (opt_key == "support_type" && m_mode == comSimple) {
        DynamicPrintConfig new_conf = *m_config;
        new_conf.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(smsDefault));
        m_config_manipulation.apply(m_config, &new_conf);
    }

    // BBS popup a message to ask the user to set optimum parameters for support interface if support materials are used.
    // EdgeSlicer: offered for any interface filament other than the print's, once per filament pair
    // per session (a No is remembered), and never while the top Z distance itself is edited.
    if (opt_key == "support_interface_filament" || opt_key == "wall_filament") {
        if (m_config_manipulation.offer_support_top_z_zero(m_config, opt_key))
            wxGetApp().plater()->update();
    }

    // EdgeSlicer: switching the interlock on (or raising its woven layers) offers once to raise the
    // interface layers to 1 + woven layers; No turns the interlock off.
    // Interlock and support filament matching cannot run together: turning one on while the other
    // is on asks which to keep; the layer check runs only if the interlock is still on after that.
    if (opt_key == "support_interface_interlock" || opt_key == "support_interface_interlock_layers" ||
        opt_key == "support_filament_matching") {
        bool changed = m_config_manipulation.check_support_interlock_matching(m_config, opt_key);
        if (opt_key != "support_filament_matching")
            changed |= m_config_manipulation.check_support_interlock_interface_layers(m_config);
        if (changed)
            wxGetApp().plater()->update();
    }

    if(opt_key == "make_overhang_printable"){
        if(m_config->opt_bool("make_overhang_printable")){
            wxString msg_text = _(
                L("Enabling this option will modify the model's shape. If your print requires precise dimensions or is part of an "
                  "assembly, it's important to double-check whether this change in geometry impacts the functionality of your print."));
            msg_text += "\n\n" + _(L("Are you sure you want to enable this option?"));
            MessageDialog dialog(wxGetApp().plater(), msg_text, "", wxICON_WARNING | wxYES | wxNO);
            dialog.SetButtonLabel(wxID_YES, _L("Enable"));
            dialog.SetButtonLabel(wxID_NO, _L("Cancel"));
            if (dialog.ShowModal() == wxID_NO) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("make_overhang_printable", new ConfigOptionBool(false));
                m_config_manipulation.apply(m_config, &new_conf);
                wxGetApp().plater()->update();
            }
        }
    }

    if (opt_key == "sparse_infill_rotate_template") {
        // Orca: show warning dialog if rotate template for solid infill if not support
        const auto _sparse_infill_pattern = m_config->option<ConfigOptionEnum<InfillPattern>>("sparse_infill_pattern")->value;
        bool       is_safe_to_rotate      = _sparse_infill_pattern == ipRectilinear || _sparse_infill_pattern == ipLine ||
                                 _sparse_infill_pattern == ipZigZag || _sparse_infill_pattern == ipCrossZag ||
                                 _sparse_infill_pattern == ipLockedZag;
        
        auto new_value = boost::any_cast<std::string>(value);
        is_safe_to_rotate = is_safe_to_rotate || new_value.empty();

        if (!is_safe_to_rotate) {
            wxString msg_text = _(
                L("Infill patterns are typically designed to handle rotation automatically to ensure proper printing and achieve their "
                  "intended effects (e.g., Gyroid, Cubic). Rotating the current sparse infill pattern may lead to insufficient support. "
                  "Please proceed with caution and thoroughly check for any potential printing issues."
                  "Are you sure you want to enable this option?"));
            msg_text += "\n\n" + _(L("Are you sure you want to enable this option?"));
            MessageDialog dialog(wxGetApp().plater(), msg_text, "", wxICON_WARNING | wxYES | wxNO);
            dialog.SetButtonLabel(wxID_YES, _L("Enable"));
            dialog.SetButtonLabel(wxID_NO, _L("Cancel"));
            if (dialog.ShowModal() == wxID_NO) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("sparse_infill_rotate_template", new ConfigOptionString(""));
                m_config_manipulation.apply(m_config, &new_conf);
                wxGetApp().plater()->update();
            }
        }
    }

    // The first layer is held to the same printer limits as the layer height (same Adjust / Ignore dialog).
    if (opt_key == "initial_layer_print_height") {
        if (m_config_manipulation.check_layer_height(m_config, "initial_layer_print_height"))
            wxGetApp().plater()->update();
    }

    if(opt_key=="layer_height"){
        double layer_height_floor = 0., layer_height_ceil = 0.;
        m_config_manipulation.layer_height_limits(layer_height_floor, layer_height_ceil);
        const auto lh = m_config->opt_float("layer_height");
        const bool exceed_minimum_flag = layer_height_floor > EPSILON && lh < layer_height_floor - EPSILON;
        const bool exceed_maximum_flag = layer_height_ceil > EPSILON && lh > layer_height_ceil + EPSILON;

        // Orca (#14369): shared with the per-object layer height edit. Answering "Ignore" keeps the typed value.
        if (m_config_manipulation.check_layer_height(m_config))
            wxGetApp().plater()->update();

        // Advisory: Subdivide Mix Layer enabled while layer height is in range but
        // at or below 0.1 mm — the subdivided height may fall outside the supported range.
        // Uses the same RichMessageDialog control as the other batch-match/Subdivide prompts
        // so the warning reads as the same dialog family.
        if (!exceed_minimum_flag && !exceed_maximum_flag &&
            m_config->has("dithering_local_z_mode") && m_config->opt_bool("dithering_local_z_mode") &&
            lh <= 0.1 + EPSILON) {
            RichMessageDialog dlg(wxGetApp().plater(),
                _L("Subdivide Mixing Layers is enabled. At a layer height of 0.1 mm or below, the subdivided layer height may fall outside the printer's supported range. This could affect print quality."),
                _L("Configuration Conflict"), wxOK);
            dlg.ShowModal();
        }
    }


    // -1 means caculate all
    auto update_flush_volume = [](int idx = -1) {
        if (idx < 0) {
            size_t filament_size = wxGetApp().plater()->get_extruder_colors_from_plater_config(nullptr, false).size();
            for (size_t i = 0; i < filament_size; ++i)
                wxGetApp().plater()->sidebar().auto_calc_flushing_volumes(i);
        }
        else
            wxGetApp().plater()->sidebar().auto_calc_flushing_volumes(idx);
        };


    string opt_key_without_idx = opt_key.substr(0, opt_key.find('#'));

    if (opt_key_without_idx == "long_retractions_when_cut") {
        unsigned char activate = boost::any_cast<unsigned char>(value);
        if (activate == 1) {
            MessageDialog dialog(wxGetApp().plater(),
                _L("Experimental feature: Retracting and cutting off the filament at a greater distance during filament changes to minimize flush. "
                    "Although it can notably reduce flush, it may also elevate the risk of nozzle clogs or other printing complications."), "", wxICON_WARNING | wxOK);
            dialog.ShowModal();
        }
    }

    if (opt_key == "filament_long_retractions_when_cut"){
        unsigned char activate = boost::any_cast<unsigned char>(value);
        if (activate == 1) {
            MessageDialog dialog(wxGetApp().plater(),
                _L("Experimental feature: Retracting and cutting off the filament at a greater distance during filament changes to minimize flush. "
                   "Although it can notably reduce flush, it may also elevate the risk of nozzle clogs or other printing complications. "
                   "Please use with the latest printer firmware."), "", wxICON_WARNING | wxOK);
            dialog.ShowModal();
        }
    }


    //Orca: sync filament num if it's a multi tool printer
    if (opt_key == "extruders_count" && !m_config->opt_bool("single_extruder_multi_material")){
        const auto *nozzle_diameter = dynamic_cast<const ConfigOptionFloats*>(m_config->option("nozzle_diameter"));
        size_t num_extruder = (nozzle_diameter != nullptr) ? nozzle_diameter->values.size() : 0;
        int         old_filament_size = wxGetApp().preset_bundle->filament_presets.size();
        std::vector<std::string> new_colors;
        for (int i = old_filament_size; i < num_extruder; ++i) {
            wxColour    new_col   = Plater::get_next_color_for_filament();
            std::string new_color = new_col.GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
            new_colors.push_back(new_color);
        }
        // Ultra: never SHRINK the project's filament list below its current size on a printer switch.
        // A dual-nozzle Bambu machine (H2D/H2D Pro/H2C: nozzle_diameter.size()==2, single_extruder_
        // multi_material=0) still drives many filaments via AMS + the filament map, so the filament
        // count must not follow the physical nozzle count. This generalizes the former U1-only
        // "don't shrink" guard to every printer; a genuine nozzle increase still appends one filament
        // per new nozzle via new_colors above. (The multi-nozzle grouping engine handles the actual
        // filament->nozzle assignment; the count must simply be preserved here.)
        num_extruder = std::max<size_t>(num_extruder, size_t(old_filament_size));
        wxGetApp().preset_bundle->set_num_filaments(num_extruder, new_colors);
        wxGetApp().plater()->on_filaments_change(num_extruder);
        wxGetApp().get_tab(Preset::TYPE_PRINT)->update();
        wxGetApp().preset_bundle->export_selections(*wxGetApp().app_config);
    }

    //Orca: disable purge_in_prime_tower if single_extruder_multi_material is disabled
    if (opt_key == "single_extruder_multi_material" && m_config->opt_bool("single_extruder_multi_material") == false){
        DynamicPrintConfig new_conf = *m_config;
        new_conf.set_key_value("purge_in_prime_tower", new ConfigOptionBool(false));
        m_config_manipulation.apply(m_config, &new_conf);
    }

    if (m_postpone_update_ui) {
        // It means that not all values are rolled to the system/last saved values jet.
        // And call of the update() can causes a redundant check of the config values,
        return;
    }

    const bool refresh_mixed_filament_panel =
        (m_type == Preset::TYPE_PRINT && opt_key == "mixed_filament_component_bias_enabled") ||
        // Mixed color sublayer P2: the sidebar's sub-layer badges and broken-row marks follow the two process
        // defaults (refreshed below, after dithering_local_z_mode reached project_config).
        (m_type == Preset::TYPE_PRINT && (opt_key == "enable_mixed_color_sublayer" || opt_key == "dithering_local_z_mode")) ||
        (m_type == Preset::TYPE_FILAMENT && opt_key == "filament_type");

    // Keep Mixed Filaments global settings in sync with project_config. In
    // full_fff_config(), project_config is applied last and would otherwise
    // override the edited print preset value from the Others panel.
    if (m_type == Preset::TYPE_PRINT &&
        (opt_key == "mixed_filament_gradient_mode" ||
         opt_key == "mixed_filament_height_lower_bound" ||
         opt_key == "mixed_filament_height_upper_bound" ||
         opt_key == "mixed_color_layer_height_a" ||
         opt_key == "mixed_color_layer_height_b" ||
         opt_key == "mixed_filament_advanced_dithering" ||
         opt_key == "mixed_filament_pointillism_pixel_size" ||
         opt_key == "mixed_filament_pointillism_line_gap" ||
         opt_key == "mixed_filament_component_bias_enabled" ||
         opt_key == "mixed_filament_surface_indentation" ||
         opt_key == "mixed_filament_region_collapse" ||
         opt_key == "dithering_z_step_size" ||
         opt_key == "dithering_local_z_mode" ||
         opt_key == "dithering_local_z_whole_objects" ||
         opt_key == "dithering_local_z_infill" ||
         opt_key == "dithering_local_z_direct_multicolor" ||
         opt_key == "dithering_step_painted_zones_only" ||
         opt_key == "mixed_filament_definitions")) {
        DynamicPrintConfig &project_cfg = wxGetApp().preset_bundle->project_config;
        if (const ConfigOption *opt = m_config->option(opt_key))
            project_cfg.set_key_value(opt_key, opt->clone());
    }

    update();
    refresh_page_rows();

    if (refresh_mixed_filament_panel && wxGetApp().plater() != nullptr) {
        wxGetApp().sidebar().update_mixed_filament_panel(false);
        wxGetApp().sidebar().update_color_mix_panel();
    }
}

void Tab::refresh_page_rows()
{
    if(m_active_page)
        m_active_page->update_visibility(view_filter(), true);
    m_page_view->GetParent()->Layout();
}

void Tab::show_timelapse_warning_dialog() {
    if (!m_is_timelapse_wipe_tower_already_prompted) {
        wxString      msg_text = _(L("When recording timelapse without toolhead, it is recommended to add a \"Timelapse Wipe Tower\" \n"
                                "by right-click the empty position of build plate and choose \"Add Primitive\"->\"Timelapse Wipe Tower\"."));
        msg_text += "\n";
        MessageDialog dialog(nullptr, msg_text, "", wxICON_WARNING | wxOK);
        dialog.ShowModal();
        m_is_timelapse_wipe_tower_already_prompted = true;
    }
}

// Show/hide the 'purging volumes' button
void Tab::update_wiping_button_visibility() {
    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptSLA)
        return; // ys_FIXME
    // Orca: it's not used
    //
    // bool wipe_tower_enabled = dynamic_cast<ConfigOptionBool*>(  (m_preset_bundle->prints.get_edited_preset().config  ).option("enable_prime_tower"))->value;
    // bool multiple_extruders = dynamic_cast<ConfigOptionFloats*>((m_preset_bundle->printers.get_edited_preset().config).option("nozzle_diameter"))->values.size() > 1;
    // auto wiping_dialog_button = wxGetApp().sidebar().get_wiping_dialog_button();
    // if (wiping_dialog_button) {
    //     wiping_dialog_button->Show(wipe_tower_enabled && multiple_extruders);
    //     wiping_dialog_button->GetParent()->Layout();
    // }

}

void Tab::activate_option(const std::string& opt_key, const wxString& category)
{
    wxString page_title = translate_category(category, m_type);

    // Bambu and Custom settings view: search (and hints) find every Advanced option; jumping to one the view hides
    // reveals that line in place, with a chip, instead of switching the view.
    if (view_filter().keyed() && wxGetApp().settings_view_revealed().insert(SettingsViewKeys::base_key(opt_key)).second)
        update_visibility();

    if (m_tabctrl->GetFirstVisibleItem() < 0)
        return;

    // We should to activate a tab with searched option, if it doesn't.
    // And do it before finding of the cur_item to avoid a case when Tab isn't activated jet and all treeItems are invisible
    //BBS: GUI refactor
    //wxGetApp().mainframe->select_tab(this);
    wxGetApp().mainframe->select_tab((wxPanel*)m_parent);
    // The process, object and plate settings are in the sidebar, which may be collapsed or behind another window.
    if (m_parent == wxGetApp().params_panel())
        wxGetApp().plater()->reveal_sidebar_section(SidebarSections::Section::Process);

    // The strip lists the shown pages only: its items are matched with the pages by title, as everywhere else here. Their
    // numbers differ from m_pages' as soon as an earlier page is hidden (Speed in Basic).
    std::vector<wxString> titles;
    for (const PageShp& page : m_pages)
        titles.push_back(translate_category(page->title(), m_type));
    const auto wanted = [&](int index) {
        if (!page_title.empty())
            return titles[index] == page_title;
        // The user's "Frequent" page has copies: the setting's own page is meant.
        if (custom_view_sets() != nullptr && m_pages[index]->view_key == CustomViewSets::frequent_page)
            return false;
        for (const auto& group : m_pages[index]->m_optgroups)
            for (const Line& line : group->get_lines())
                for (const Option& option : line.get_options())
                    if (option.opt.opt_key == opt_key)
                        return true;
        return false;
    };
    const auto find_item = [&]() {
        std::vector<wxString> items;
        for (unsigned int i = 0; i < m_tabctrl->GetCount(); ++i)
            items.push_back(m_tabctrl->GetItemText(i));
        return SettingsPageStrip::item_of_page(items, titles, wanted);
    };
    int item = find_item();
    if (item < 0 && view_filter().custom != nullptr)
        // Another setting switches this one off, so its line alone did not bring its hidden page back: open the page.
        for (int index = 0; index < int(m_pages.size()); ++index)
            if (wanted(index)) {
                reveal_hidden_settings(*m_pages[index]);
                item = find_item();
                break;
            }
    if (item >= 0)
        m_tabctrl->SelectItem(item);

    // Before the focus: a window that is hidden cannot take it.
    open_section_of(opt_key);

    auto set_focus = [](wxWindow* win) {
        win->SetFocus();
#ifdef WIN32
        if (wxTextCtrl* text = dynamic_cast<wxTextCtrl*>(win))
            text->SetSelection(-1, -1);
        else if (wxSpinCtrl* spin = dynamic_cast<wxSpinCtrl*>(win))
            spin->SetSelection(-1, -1);
#endif // WIN32
    };

    // Focusing a window makes the page scroll to it; ask for the scroll when the focus did not get there.
    auto scroll_to_unfocused = [this](wxWindow* win) {
        if (!win->HasFocus()) {
            wxScrollEvent evt(wxEVT_SCROLL_CHANGED);
            evt.SetEventObject(win);
            wxPostEvent(m_page_view, evt);
        }
    };

    Field* field = get_field(opt_key);

    // focused selected field
    if (field) {
        set_focus(field->getWindow());
        scroll_to_unfocused(field->getWindow());
    }
    else if (Line* line = get_line(opt_key); line && line->widget_sizer) {
        // A widget row has no Field: use its first shown control instead.
        for (auto* child : line->widget_sizer->GetChildren()) {
            wxWindow* win = child->IsWindow() ? child->GetWindow() : nullptr;
            if (win == nullptr || !win->IsShown())
                continue;
            if (win->IsEnabled())
                set_focus(win);
            scroll_to_unfocused(win);
            break;
        }
    }
    else if (category == "Single extruder MM setup") {
       // When we show and hide "Single extruder MM setup" page,
       // related options are still in the search list
       // So, let's hightlighte a "single_extruder_multi_material" option,
       // as a "way" to show hidden page again
       field = get_field("single_extruder_multi_material");
       if (field)
           set_focus(field->getWindow());
    }

    m_highlighter.init(get_custom_ctrl_with_blinking_ptr(opt_key));
}

void Tab::apply_searcher()
{
    wxGetApp().sidebar().get_searcher().apply(m_config, m_type, m_mode);
}

void Tab::cache_config_diff(const std::vector<std::string>& selected_options, const DynamicPrintConfig* config/* = nullptr*/)
{
    m_cache_config.apply_only(config ? *config : m_presets->get_edited_preset().config, selected_options);
}

void Tab::apply_config_from_cache()
{
    bool was_applied = false;
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": enter");
    // check and apply extruders count for printer preset
    if (m_type == Preset::TYPE_PRINTER)
        was_applied = static_cast<TabPrinter*>(this)->apply_extruder_cnt_from_cache();

    if (!m_cache_config.empty()) {
        // Apply to edited preset (官方版本的简单实现)
        m_presets->get_edited_preset().config.apply(m_cache_config);
        m_cache_config.clear();
        was_applied = true;
    }

    if (was_applied) {
        update_dirty();
        // 标记为 dirty 以保留修改
        m_presets->get_edited_preset().is_dirty = true;
    }
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": exit, was_applied=%1%")%was_applied;
}

// Call a callback to update the selection of presets on the plater:
// To update the content of the selection boxes,
// to update the filament colors of the selection boxes,
// to update the "dirty" flags of the selection boxes,
// to update number of "filament" selection boxes when the number of extruders change.
void Tab::on_presets_changed()
{
    if (wxGetApp().plater() == nullptr)
        return;

    // Instead of PostEvent (EVT_TAB_PRESETS_CHANGED) just call update_presets
    wxGetApp().plater()->sidebar().update_presets(m_type);

    bool is_bbl_vendor_preset = wxGetApp().preset_bundle->is_bbl_vendor();
    if (is_bbl_vendor_preset) {
        wxGetApp().plater()->get_partplate_list().set_render_option(true, true);
        if (wxGetApp().preset_bundle->printers.get_edited_preset().has_cali_lines(wxGetApp().preset_bundle)) {
            wxGetApp().plater()->get_partplate_list().set_render_cali(true);
        } else {
            wxGetApp().plater()->get_partplate_list().set_render_cali(false);
        }
    } else {
        wxGetApp().plater()->get_partplate_list().set_render_option(false, true);
        wxGetApp().plater()->get_partplate_list().set_render_cali(false);
    }

    // Per-nozzle process P1: another printer brings its own remembered per-nozzle processes; a changed
    // nozzle drops the processes that no longer fit it. Before the process tab reloads its nozzle switch.
    if (m_type == Preset::TYPE_PRINTER) {
        // Owner bug 2026-11-08: a printer of another filament routing layout (H3C -> H2C -> U1) starts from a fresh project's
        // filament map, pins and tool assignment; the plates' maps and dual-nozzle confirmations go with them. First, so the
        // remembered nozzles restored below are not reset.
        if (wxGetApp().preset_bundle->update_filament_routing_for_printer()) {
            for (PartPlate *plate : wxGetApp().plater()->get_partplate_list().get_plate_list())
                if (plate != nullptr && plate->reset_filament_routing())
                    plate->update_slice_result_valid_state(false);
            wxGetApp().CallAfter([]() {
                if (Plater *plater = wxGetApp().plater(); plater != nullptr)
                    plater->sidebar().update_filament_tool_buttons();
            });
        }
        // Whatever the layout check decided (a project opened for another printer keeps its plates' maps): no plate map
        // may name an extruder this printer lacks or miss a filament (an H2C manual map on a P3C, user report on 2.4.9.14).
        {
            PresetBundle &bundle  = *wxGetApp().preset_bundle;
            const auto   *nozzles = bundle.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
            wxGetApp().plater()->get_partplate_list().fit_filament_maps(bundle.filament_presets.size(), nozzles != nullptr ? nozzles->values.size() : 1);
        }
        // Per-nozzle process P7 first: the processes that fit a nozzle depend on the size it carries in this project.
        // Owner bugs 2026-11-06: another printer model (startup included) gets its remembered nozzles back (rack slots, sizes,
        // flow types). The sidebar was updated above, before they were back: the nozzle UI, filament lists and Tabs follow.
        const bool rack_restored = wxGetApp().preset_bundle->update_nozzle_diameter_override_for_printer(*wxGetApp().app_config);
        wxGetApp().preset_bundle->update_nozzle_processes_for_printer(*wxGetApp().app_config);
        // Owner hand test 2026-12-03: on a mixed-nozzle project, a Plate or tool process made for another size is replaced.
        if (Plater *plater = wxGetApp().plater(); plater != nullptr)
            plater->replace_incompatible_nozzle_processes();
        // Owner bug 2026-11-07: a switch from another model can land on that printer's nozzle variant (H2S 0.8 -> H3C 0.8 with a
        // rack of 0.4 nozzles): the variant then follows the restored extruder size (#911), so the Plate's processes fit it.
        if (rack_restored)
            wxGetApp().CallAfter([]() {
                if (Plater *plater = wxGetApp().plater(); plater != nullptr) {
                    plater->sidebar().on_nozzle_sizes_changed();
                    plater->sidebar().follow_nozzle_sizes_with_printer_variant();
                }
            });
    }

    // Printer selected at the Printer tab, update "compatible" marks at the print and filament selectors.
    for (auto t: m_dependent_tabs)
    {
        Tab* tab = wxGetApp().get_tab(t);
        // If the printer tells us that the print or filament/sla_material preset has been switched or invalidated,
        // refresh the print or filament/sla_material tab page.
        // But if there are options, moved from the previously selected preset, update them to edited preset
        tab->apply_config_from_cache();
        tab->load_current_preset();
    }
    // clear m_dependent_tabs after first update from select_preset()
    // to avoid needless preset loading from update() function
    m_dependent_tabs.clear();

    wxGetApp().plater()->update_project_dirty_from_presets();
}

void Tab::build_preset_description_line(ConfigOptionsGroup* optgroup)
{
    auto description_line = [this](wxWindow* parent) {
        return description_line_widget(parent, &m_parent_preset_description_line);
    };

    auto detach_preset_btn = [this](wxWindow* parent) {
        m_detach_preset_btn = new ScalableButton(parent, wxID_ANY, "lock_normal", "",
                                                 wxDefaultSize, wxDefaultPosition, wxBU_LEFT | wxBU_EXACTFIT, true);
        ScalableButton* btn = m_detach_preset_btn;
        btn->SetFont(Slic3r::GUI::wxGetApp().normal_font());

        auto sizer = new wxBoxSizer(wxHORIZONTAL);
        sizer->Add(btn);

        btn->Bind(wxEVT_BUTTON, [this, parent](wxCommandEvent&)
        {
        	bool system = m_presets->get_edited_preset().is_system;
        	bool dirty  = m_presets->get_edited_preset().is_dirty;
            wxString msg_text = system ?
            	_(L("A copy of the current system preset will be created, which will be detached from the system preset.")) :
                _(L("The current custom preset will be detached from the parent system preset."));
            if (dirty) {
	            msg_text += "\n\n";
            	msg_text += _(L("Modifications to the current profile will be saved."));
            }
            msg_text += "\n\n";
            msg_text += _(L("This action is not revertible.\nDo you want to proceed?"));

            //wxMessageDialog dialog(parent, msg_text, _(L("Detach preset")), wxICON_WARNING | wxYES_NO | wxCANCEL);
            MessageDialog dialog(parent, msg_text, _(L("Detach preset")), wxICON_WARNING | wxYES_NO | wxCANCEL);
            if (dialog.ShowModal() == wxID_YES)
                save_preset(m_presets->get_edited_preset().is_system ? std::string() : m_presets->get_edited_preset().name, true);
        });

        btn->Hide();

        return sizer;
    };

    Line line = Line{ "", "" };
    line.full_width = 1;

    line.append_widget(description_line);
    line.append_widget(detach_preset_btn);
    optgroup->append_line(line);
}

void Tab::update_preset_description_line()
{
    const Preset* parent = m_presets->get_selected_preset_parent();
    const Preset& preset = m_presets->get_edited_preset();

    wxString description_line;

    if (preset.is_default) {
        description_line = _(L("This is a default preset."));
    } else if (preset.is_system) {
        description_line = _(L("This is a system preset."));
    } else if (parent == nullptr) {
        description_line = _(L("Current preset is inherited from the default preset."));
    } else {
        std::string name = parent->name;
        boost::replace_all(name, "&", "&&");
        description_line = _(L("Current preset is inherited from")) + ":\n\t" + from_u8(name);
    }

    if (preset.is_default || preset.is_system)
        description_line += "\n\t" + _(L("It can't be deleted or modified.")) + "\n\t" +
                            _(L("Any modifications should be saved as a new preset inherited from this one.")) + "\n\t" +
                            _(L("To do that please specify a new name for the preset."));

    if (parent && parent->vendor) {
        description_line += "\n\n" + _(L("Additional information:")) + "\n";
        description_line += "\t" + _(L("vendor")) + ": " + (m_type == Slic3r::Preset::TYPE_PRINTER ? "\n\t\t" : "") + parent->vendor->name +
                            ", ver: " + parent->vendor->config_version.to_string();
        if (m_type == Slic3r::Preset::TYPE_PRINTER) {
            const std::string& printer_model = preset.config.opt_string("printer_model");
            if (!printer_model.empty())
                description_line += "\n\n\t" + _(L("printer model")) + ": \n\t\t" + printer_model;
            switch (preset.printer_technology()) {
            case ptFFF: {
                // FIXME add prefered_sla_material_profile for SLA
                const std::string&              default_print_profile = preset.config.opt_string("default_print_profile");
                const std::vector<std::string>& default_filament_profiles =
                    preset.config.option<ConfigOptionStrings>("default_filament_profile")->values;
                if (!default_print_profile.empty())
                    description_line += "\n\n\t" + _(L("default print profile")) + ": \n\t\t" + default_print_profile;
                if (!default_filament_profiles.empty()) {
                    description_line += "\n\n\t" + _(L("default filament profile")) + ": \n\t\t";
                    for (auto& profile : default_filament_profiles) {
                        if (&profile != &*default_filament_profiles.begin())
                            description_line += ", ";
                        description_line += profile;
                    }
                }
                break;
            }
            case ptSLA: {
                // FIXME add prefered_sla_material_profile for SLA
                const std::string& default_sla_material_profile = preset.config.opt_string("default_sla_material_profile");
                if (!default_sla_material_profile.empty())
                    description_line += "\n\n\t" + _(L("default SLA material profile")) + ": \n\t\t" + default_sla_material_profile;

                const std::string& default_sla_print_profile = preset.config.opt_string("default_sla_print_profile");
                if (!default_sla_print_profile.empty())
                    description_line += "\n\n\t" + _(L("default SLA print profile")) + ": \n\t\t" + default_sla_print_profile;
                break;
            }
            default: break;
            }
        } else if (!preset.alias.empty()) {
            description_line += "\n\n\t" + _(L("full profile name")) + ": \n\t\t" + preset.name;
            description_line += "\n\t" + _(L("symbolic profile name")) + ": \n\t\t" + preset.alias;
        }
    }

    m_parent_preset_description_line->SetText(description_line, false);

    if (m_detach_preset_btn)
        m_detach_preset_btn->Show(parent && parent->is_system && !preset.is_default);
    apply_folds();
    // BBS: GUI refactor
    // Layout();
    m_parent->Layout();
}

void Tab::update_optional_rows()
{
    if (m_detach_preset_btn != nullptr) {
        const Preset& preset = m_presets->get_edited_preset();
        const Preset* parent = m_presets->get_selected_preset_parent();
        m_detach_preset_btn->Show(parent != nullptr && parent->is_system && !preset.is_default);
        apply_folds();
    }
    update_gcode_sync_widgets();
}

void Tab::update_frequently_changed_parameters()
{
    const bool is_fff = supports_printer_technology(ptFFF);
    auto og_freq_chng_params = wxGetApp().sidebar().og_freq_chng_params(is_fff);
    if (!og_freq_chng_params) return;

    og_freq_chng_params->set_value("support", support_combo_value_for_config(*m_config, is_fff));
    if (! is_fff)
        og_freq_chng_params->set_value("pad", pad_combo_value_for_config(*m_config));

    const std::string updated_value_key = is_fff ? "sparse_infill_density" : "pad_enable";

    const boost::any val = og_freq_chng_params->get_config_value(*m_config, updated_value_key);
    og_freq_chng_params->set_value(updated_value_key, val);

    if (is_fff)
    {
        og_freq_chng_params->set_value("brim", bool(m_config->opt_float("brim_width") > 0.0));
        update_wiping_button_visibility();
    }
}

//BBS: BBS new parameter list
void TabPrint::build()
{
    if (m_presets == nullptr)
        m_presets = &m_preset_bundle->prints;
    load_initial_data();
    // Per-nozzle process P8: [Plate] [T1 0.4] ... leads the Process tab.
    create_tool_selector();

    // Empty and not shown until the user fills it in the Custom settings view (update_frequent_page()).
    if (m_type == Preset::TYPE_PRINT)
        add_options_page(L("Frequent"), "empty");

    auto page = add_options_page(L("Quality"), "custom-gcode_quality"); // ORCA: icon only visible on placeholders
        auto optgroup = page->new_optgroup(L("Layer height"), L"param_layer_height");
        optgroup->append_single_option_line("layer_height","quality_settings_layer_height");
        optgroup->append_single_option_line("initial_layer_print_height","quality_settings_layer_height");

        optgroup = page->new_optgroup(L("Line width"), L"param_line_width");
        optgroup->append_single_option_line("line_width","quality_settings_line_width");
        optgroup->append_single_option_line("initial_layer_line_width","quality_settings_line_width");
        // Bambu Studio 02.09.01.70 Tab.cpp:3118, right under the initial layer line width.
        optgroup->append_single_option_line("initial_layer_infill_line_width","quality_settings_line_width");
        optgroup->append_single_option_line("outer_wall_line_width","quality_settings_line_width");
        optgroup->append_single_option_line("inner_wall_line_width","quality_settings_line_width");
        optgroup->append_single_option_line("top_surface_line_width","quality_settings_line_width");
        optgroup->append_single_option_line("sparse_infill_line_width","quality_settings_line_width");
        optgroup->append_single_option_line("internal_solid_infill_line_width","quality_settings_line_width");
        optgroup->append_single_option_line("support_line_width","quality_settings_line_width");
        optgroup->append_single_option_line("bridge_line_width","quality_settings_line_width");
        // Per-nozzle process P8: the P6 "Line widths per nozzle" table is retired. Each tool's widths come from its own
        // process (the selector at the top of this tab); an older project's process_nozzle_line_widths is still read.

        optgroup = page->new_optgroup(L("Seam"), L"param_seam");
        optgroup->append_single_option_line("seam_position", "quality_settings_seam#seam-position");
        optgroup->append_single_option_line("staggered_inner_seams", "quality_settings_seam#staggered-inner-seams");
        optgroup->append_single_option_line("seam_prefer_part_joints", "quality_settings_seam#seam-position");
        optgroup->append_single_option_line("seam_gap","quality_settings_seam#seam-gap");
        optgroup->append_single_option_line("seam_slope_type", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_conditional", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("scarf_angle_threshold", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("scarf_overhang_threshold", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("scarf_joint_speed", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_start_height", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_entire_loop", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_min_length", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_steps", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("scarf_joint_flow_ratio", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_inner_walls", "quality_settings_seam#scarf-joint-seam");
        optgroup->append_single_option_line("role_based_wipe_speed","quality_settings_seam#role-based-wipe-speed");
        optgroup->append_single_option_line("wipe_speed", "quality_settings_seam#wipe-speed");
        optgroup->append_single_option_line("wipe_on_loops","quality_settings_seam#wipe-on-loop-inward-movement");
        optgroup->append_single_option_line("wipe_inward", "quality_settings_seam#wipe-inward");
        optgroup->append_single_option_line("wipe_inward_distance", "quality_settings_seam#wipe-inward");
        optgroup->append_single_option_line("wipe_before_external_loop","quality_settings_seam#wipe-before-external");
        optgroup->append_single_option_line("retract_after_outer_wall", "quality_settings_seam#retract-after-outer-wall");


        optgroup = page->new_optgroup(L("Precision"), L"param_precision");
        optgroup->append_single_option_line("slice_closing_radius", "quality_settings_precision#slice-gap-closing-radius");
        optgroup->append_single_option_line("resolution", "quality_settings_precision#resolution");
        optgroup->append_single_option_line("enable_arc_fitting", "quality_settings_precision#arc-fitting");
        optgroup->append_single_option_line("xy_hole_compensation", "quality_settings_precision#x-y-compensation");
        optgroup->append_single_option_line("xy_contour_compensation", "quality_settings_precision#x-y-compensation");
        // Bambu Studio 2.9.1 auto circle compensation (Tab.cpp:3149-3150), next to the fixed X-Y compensation it replaces.
        optgroup->append_single_option_line("enable_circle_compensation", "quality_settings_precision#x-y-compensation");
        optgroup->append_single_option_line("circle_compensation_manual_offset", "quality_settings_precision#x-y-compensation");
        optgroup->append_single_option_line("apply_scarf_seam_on_circles", "quality_settings_precision#x-y-compensation");
        optgroup->append_single_option_line("elefant_foot_compensation", "quality_settings_precision#elephant-foot-compensation");
        optgroup->append_single_option_line("elefant_foot_layers_density", "quality_settings_precision#elephant-foot-compensation");
        optgroup->append_single_option_line("elefant_foot_compensation_layers", "quality_settings_precision#elephant-foot-compensation");
        optgroup->append_single_option_line("precise_outer_wall", "quality_settings_precision#precise-wall");
        optgroup->append_single_option_line("precise_z_height", "quality_settings_precision#precise-z-height");
        optgroup->append_single_option_line("hole_to_polyhole", "quality_settings_precision#polyholes");
        optgroup->append_single_option_line("hole_to_polyhole_threshold", "quality_settings_precision#polyholes");
        optgroup->append_single_option_line("hole_to_polyhole_twisted", "quality_settings_precision#polyholes");
        optgroup->append_single_option_line("hole_to_polyhole_max_edges", "quality_settings_precision#polyholes");

        optgroup = page->new_optgroup(L("Ironing"), L"param_ironing");
        optgroup->append_single_option_line("ironing_type", "quality_settings_ironing#type");
        optgroup->append_single_option_line("ironing_pattern", "quality_settings_ironing#pattern");
        optgroup->append_single_option_line("ironing_flow", "quality_settings_ironing#flow");
        optgroup->append_single_option_line("ironing_spacing", "quality_settings_ironing#line-spacing");
        optgroup->append_single_option_line("ironing_inset", "quality_settings_ironing#inset");
        optgroup->append_single_option_line("ironing_angle", "quality_settings_ironing#angle-offset");
        optgroup->append_single_option_line("ironing_angle_fixed", "quality_settings_ironing#fixed-angle");

        optgroup = page->new_optgroup(L("Z contouring"), L"param_z_contouring");
        optgroup->append_single_option_line("zaa_enabled", "quality_settings_z_contouring");
        optgroup->append_single_option_line("zaa_minimize_perimeter_height", "quality_settings_z_contouring#minimize-wall-height-angle");
        optgroup->append_single_option_line("zaa_min_z", "quality_settings_z_contouring#minimum-z-height");
        optgroup->append_single_option_line("zaa_dont_alternate_fill_direction", "quality_settings_z_contouring#dont-alternate-fill-direction");
        optgroup->append_single_option_line("zaa_speed_scaling", "quality_settings_z_contouring#constant-flow-speed-scaling");
        optgroup->append_single_option_line("zaa_max_segment_rate", "quality_settings_z_contouring");
        // EdgeSlicer: curved tops (experimental, off by default).
        optgroup->append_single_option_line("curved_tops_enabled");
        optgroup->append_single_option_line("curved_tops_layers");
        optgroup->append_single_option_line("curved_tops_max_angle");
        optgroup->append_single_option_line("curved_tops_nozzle_tolerance");
        optgroup->append_single_option_line("curved_tops_pattern");

        // EdgeSlicer, curved tops P3: developer overrides. Every line is comDevelop, so the whole group
        // shows only in Developer mode; the slicer ignores the values outside it (CurvedTops.hpp).
        optgroup = page->new_optgroup(L("Curved tops - developer overrides"), L"param_z_contouring");
        for (const char *key : { "curved_tops_dev_angle_ceiling", "curved_tops_dev_head_lowest_part", "curved_tops_dev_clearance_margin",
                                 "curved_tops_dev_flank_margin", "curved_tops_dev_land_tolerance", "curved_tops_dev_reach_margin",
                                 "curved_tops_dev_speed_cap", "curved_tops_dev_wipe_speed_cap", "curved_tops_dev_safe_lift",
                                 "curved_tops_dev_contact_warning_only", "curved_tops_dev_allow_multiple_objects",
                                 "curved_tops_dev_allow_by_object", "curved_tops_dev_allow_multi_filament",
                                 "curved_tops_dev_allow_supports_in_reach", "curved_tops_dev_allow_material_beside",
                                 "curved_tops_dev_allow_z_contouring", "curved_tops_dev_allow_raft",
                                 "curved_tops_dev_allow_variable_layer_height", "curved_tops_dev_allow_tall_skirt",
                                 "curved_tops_dev_allow_unverified_head", "curved_tops_dev_nozzle_tolerance_unrecorded" })
            optgroup->append_single_option_line(key);

        // EdgeSlicer, Fine detail P1 (design B, D5): the one "Wall generator" group is split by what the settings do to
        // the print. Keys are unchanged; the old labels stay searchable (Search.cpp).
        optgroup = page->new_optgroup(L("Wall generator"), L"param_wall_generator");
        optgroup->append_single_option_line("wall_generator", "quality_settings_wall_generator");

        optgroup = page->new_optgroup(L("Thin features"), L"param_wall_generator");
        optgroup->append_single_option_line("fine_detail", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("thin_feature_line_width", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("thin_feature_min_size", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("fine_detail_speed", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("min_feature_size", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("min_bead_width", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("initial_layer_min_bead_width", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("min_length_factor", "quality_settings_wall_generator#arachne");
        if (m_type == Preset::TYPE_PRINT) {
            // The percent values above in millimetres for the printer's nozzle (a full-width note line, as the
            // filament price note: OG_CustomCtrl draws a labelled line from its first option).
            Line fine_detail_note_line = Line{ "", "" };
            fine_detail_note_line.full_width = 1;
            fine_detail_note_line.widget = [this](wxWindow* parent) { return fine_detail_note_create_widget(parent); };
            optgroup->append_line(fine_detail_note_line);
        }

        optgroup = page->new_optgroup(L("Wall count changes"), L"param_wall_generator");
        optgroup->append_single_option_line("min_odd_wall_line_width", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("min_even_wall_line_width", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("wall_transition_angle", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("wall_transition_filter_deviation", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("wall_transition_length", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("wall_distribution_count", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("wall_maximum_resolution", "quality_settings_wall_generator#arachne");
        optgroup->append_single_option_line("wall_maximum_deviation", "quality_settings_wall_generator#arachne");

        optgroup = page->new_optgroup(L("Walls and surfaces"), L"param_wall_surface");
        optgroup->append_single_option_line("wall_sequence", "quality_settings_wall_and_surfaces#walls-printing-order");
        optgroup->append_single_option_line("is_infill_first", "quality_settings_wall_and_surfaces#print-infill-first");
        optgroup->append_single_option_line("first_layer_infill_first", "quality_settings_wall_and_surfaces#print-infill-first-on-first-layer");
        optgroup->append_single_option_line("wall_direction", "quality_settings_wall_and_surfaces#wall-loop-direction");
        optgroup->append_single_option_line("print_flow_ratio", "quality_settings_wall_and_surfaces#surface-flow-ratio");
        optgroup->append_single_option_line("top_solid_infill_flow_ratio", "quality_settings_wall_and_surfaces#surface-flow-ratio");
        optgroup->append_single_option_line("bottom_solid_infill_flow_ratio", "quality_settings_wall_and_surfaces#surface-flow-ratio");
        optgroup->append_single_option_line("only_one_wall_top", "quality_settings_wall_and_surfaces#only-one-wall");
        optgroup->append_single_option_line("min_width_top_surface", "quality_settings_wall_and_surfaces#threshold");
        optgroup->append_single_option_line("only_one_wall_first_layer", "quality_settings_wall_and_surfaces#only-one-wall");
        optgroup->append_single_option_line("only_one_wall_bottom", "quality_settings_wall_and_surfaces#only-one-wall");
        optgroup->append_single_option_line("reduce_crossing_wall", "quality_settings_wall_and_surfaces#avoid-crossing-walls");
        optgroup->append_single_option_line("max_travel_detour_distance", "quality_settings_wall_and_surfaces#max-detour-length");

        optgroup->append_single_option_line("small_area_infill_flow_compensation", "quality_settings_wall_and_surfaces#small-area-flow-compensation");
        create_line_with_widget(optgroup.get(), "small_area_infill_flow_compensation_model", "quality_settings_wall_and_surfaces#flow-compensation-model", [this](wxWindow* parent) {

            Button* btn = new Button(parent, _(L("Set")) + " " + dots);
            btn->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);

            auto sizer = new wxBoxSizer(wxHORIZONTAL);
            sizer->Add(btn);

            btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
                SmallAreaInfillFlowCompensationDialog dlg(this, m_config->option<ConfigOptionStrings>("small_area_infill_flow_compensation_model")->values);
                if (dlg.ShowModal() == wxID_OK && dlg.is_modified()) {
                    load_key_value("small_area_infill_flow_compensation_model", dlg.get_parameters());
                    update_changed_ui();
                }
            });
            return sizer;
        });

        optgroup = page->new_optgroup(L("Bridging"), L"param_bridge");
        optgroup->append_single_option_line("bridge_flow", "quality_settings_bridging#flow-ratio");
	    optgroup->append_single_option_line("internal_bridge_flow", "quality_settings_bridging#flow-ratio");
        optgroup->append_single_option_line("bridge_density", "quality_settings_bridging#bridge-density");
        optgroup->append_single_option_line("internal_bridge_density", "quality_settings_bridging#bridge-density");
        optgroup->append_single_option_line("bridge_pattern", "quality_settings_bridging#bridge-pattern");
        optgroup->append_single_option_line("cantilever_bridge_pattern", "quality_settings_bridging#bridge-pattern");
        optgroup->append_single_option_line("bridge_fill_order", "quality_settings_bridging#bridge-pattern");
        optgroup->append_single_option_line("bridge_global_fill", "quality_settings_bridging#bridge-pattern");
        optgroup->append_single_option_line("bridge_expansion_extra");
        optgroup->append_single_option_line("thick_bridges", "quality_settings_bridging#thick-bridges");
        optgroup->append_single_option_line("thick_internal_bridges", "quality_settings_bridging#thick-bridges");
        optgroup->append_single_option_line("thick_wave_bridges", "quality_settings_bridging#thick-bridges");
        optgroup->append_single_option_line("enable_extra_bridge_layer", "quality_settings_bridging#extra-bridge-layers");
        optgroup->append_single_option_line("dont_filter_internal_bridges", "quality_settings_bridging#filter-out-small-internal-bridges");
        optgroup->append_single_option_line("counterbore_hole_bridging", "quality_settings_bridging#bridge-counterbore-hole");

        optgroup = page->new_optgroup(L("Overhangs"), L"param_overhang");
        optgroup->append_single_option_line("detect_overhang_wall", "quality_settings_overhangs#detect-overhang-wall");
        optgroup->append_single_option_line("unsupported_wall_last");
        optgroup->append_single_option_line("make_overhang_printable", "quality_settings_overhangs#make-overhang-printable");
        optgroup->append_single_option_line("make_overhang_printable_angle", "quality_settings_overhangs#maximum-angle");
        optgroup->append_single_option_line("make_overhang_printable_hole_size", "quality_settings_overhangs#hole-area");
        optgroup->append_single_option_line("extra_perimeters_on_overhangs", "quality_settings_overhangs#extra-perimeters-on-overhangs");
        optgroup->append_single_option_line("overhang_reverse", "quality_settings_overhangs#reverse-on-even");
        optgroup->append_single_option_line("overhang_reverse_internal_only", "quality_settings_overhangs#reverse-internal-only");
        optgroup->append_single_option_line("overhang_reverse_threshold", "quality_settings_overhangs#reverse-threshold");

    page = add_options_page(L("Strength"), "custom-gcode_strength"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Walls"), L"param_wall");
    optgroup->append_single_option_line("wall_loops", "strength_settings_walls#wall-loops");
        optgroup->append_single_option_line("alternate_extra_wall", "strength_settings_walls#alternate-extra-wall");
        optgroup->append_single_option_line("detect_thin_wall", "strength_settings_walls#detect-thin-wall");
        optgroup->append_single_option_line("offset_layers");

        optgroup = page->new_optgroup(L("Top/bottom shells"), L"param_shell");
        optgroup->append_single_option_line("top_surface_pattern", "fill-patterns#Infill of the top surface and bottom surface");
        optgroup->append_single_option_line("top_surface_fill_order", "strength_settings_top_bottom_shells#fill-order");
        optgroup->append_single_option_line("top_surface_global_fill", "strength_settings_top_bottom_shells#global-fill");
        optgroup->append_single_option_line("top_surface_density", "fill-patterns#Top and bottom surface density");
        // Shown only while top_surface_density < 100% (see ConfigManipulation::toggle_print_fff_options)
        optgroup->append_single_option_line("undertop_surface_pattern", "fill-patterns#Infill of the top surface and bottom surface");
        optgroup->append_single_option_line("top_shell_layers");
        optgroup->append_single_option_line("top_shell_thickness");
        optgroup->append_single_option_line("resin_well_mode");
        optgroup->append_single_option_line("resin_rim_layers");
        optgroup->append_single_option_line("resin_rim_wall_loops");
        optgroup->append_single_option_line("top_layer_direction", "strength_settings_infill#top-direction");
        optgroup->append_single_option_line("top_surface_expansion", "strength_settings_top_bottom_shells#surface-expansion");
        optgroup->append_single_option_line("top_surface_expansion_margin", "strength_settings_top_bottom_shells#surface-expansion-margin");
        optgroup->append_single_option_line("top_surface_expansion_direction", "strength_settings_top_bottom_shells#surface-expansion-direction");
        optgroup->append_single_option_line("top_color_penetration_layers");
        optgroup->append_single_option_line("bottom_surface_pattern", "fill-patterns#Infill of the top surface and bottom surface");
        optgroup->append_single_option_line("bottom_surface_fill_order", "strength_settings_top_bottom_shells#fill-order");
        optgroup->append_single_option_line("bottom_surface_global_fill", "strength_settings_top_bottom_shells#global-fill");
        optgroup->append_single_option_line("bottom_surface_density", "fill-patterns#Top and bottom surface density");
        optgroup->append_single_option_line("bottom_shell_layers");
        optgroup->append_single_option_line("bottom_shell_thickness");
        optgroup->append_single_option_line("bottom_layer_direction", "strength_settings_infill#direction");
        optgroup->append_single_option_line("bottom_surface_expansion", "strength_settings_top_bottom_shells#surface-expansion");
        optgroup->append_single_option_line("bottom_surface_expansion_margin", "strength_settings_top_bottom_shells#surface-expansion-margin");
        optgroup->append_single_option_line("bottom_surface_expansion_direction", "strength_settings_top_bottom_shells#surface-expansion-direction");
        optgroup->append_single_option_line("center_of_surface_pattern", "strength_settings_top_bottom_shells#center-surface-pattern-on");
        optgroup->append_single_option_line("bottom_color_penetration_layers");
        optgroup->append_single_option_line("top_bottom_infill_wall_overlap");

        // Hollowing: an even-thickness shell around an empty cavity (libslic3r/FDMHollowing.hpp).
        optgroup = page->new_optgroup(L("Hollowing"), L"param_infill");
        optgroup->append_single_option_line("hollow_interior");
        optgroup->append_single_option_line("hollow_shell_thickness");

        optgroup = page->new_optgroup(L("Infill"), L"param_infill");
        optgroup->append_single_option_line("sparse_infill_density", "strength_settings_infill#sparse-infill-density");
        optgroup->append_single_option_line("fill_multiline", "strength_settings_infill#fill-multiline");
        optgroup->append_single_option_line("sparse_infill_pattern", "strength_settings_infill#sparse-infill-pattern");
        optgroup->append_single_option_line("sparse_infill_strategy", "strength_settings_infill#strategy");
        optgroup->append_single_option_line("adaptive_infill_mode", "strength_settings_patterns#adaptive-density");
        optgroup->append_single_option_line("adaptive_infill_interior_density", "strength_settings_patterns#interior-density");
        optgroup->append_single_option_line("adaptive_infill_gradient", "strength_settings_patterns#adaptive-gradient");
        optgroup->append_single_option_line("gyroid_optimized", "strength_settings_patterns#gyroid-optimized");
        optgroup->append_single_option_line("under_top_infill_layers");
        optgroup->append_single_option_line("under_top_infill_density");
        optgroup->append_single_option_line("under_top_infill_scope");
        optgroup->append_single_option_line("under_top_infill_min_width");
        optgroup->append_single_option_line("sparse_infill_smooth_factor", "strength_settings_infill#sparse-infill-smooth-factor");
        optgroup->append_single_option_line("infill_direction", "strength_settings_infill#direction");
        optgroup->append_single_option_line("sparse_infill_rotate_template", "strength_settings_infill_rotation_template_metalanguage");
        optgroup->append_single_option_line("locked_skin_infill_pattern", "strength_settings_patterns#locked-zag");
        optgroup->append_single_option_line("skin_infill_density", "strength_settings_patterns#locked-zag");
        optgroup->append_single_option_line("locked_skeleton_infill_pattern", "strength_settings_patterns#locked-zag");
        optgroup->append_single_option_line("skeleton_infill_density", "strength_settings_patterns#locked-zag");
        optgroup->append_single_option_line("infill_lock_depth", "strength_settings_patterns#locked-zag");
        optgroup->append_single_option_line("skin_infill_depth", "strength_settings_patterns#locked-zag");
        optgroup->append_single_option_line("skin_infill_line_width", "strength_settings_patterns#locked-zag");
        optgroup->append_single_option_line("skeleton_infill_line_width", "strength_settings_patterns#locked-zag");
        optgroup->append_single_option_line("infill_instead_top_bottom_surfaces", "strength_settings_patterns#locked-zag");
        optgroup->append_single_option_line("symmetric_infill_y_axis", "strength_settings_patterns#zig-zag");
        optgroup->append_single_option_line("infill_complete_top", "strength_settings_infill#infill-complete-top");
        optgroup->append_single_option_line("infill_shift_step", "strength_settings_patterns#cross-hatch");
        optgroup->append_single_option_line("lateral_lattice_angle_1", "strength_settings_patterns#lateral-lattice");
        optgroup->append_single_option_line("lateral_lattice_angle_2", "strength_settings_patterns#lateral-lattice");
        optgroup->append_single_option_line("infill_overhang_angle", "strength_settings_patterns#lateral-honeycomb");
        optgroup->append_single_option_line("lightning_overhang_angle", "strength_settings_patterns#lightning");
        optgroup->append_single_option_line("lightning_prune_angle", "strength_settings_patterns#lightning");
        optgroup->append_single_option_line("lightning_straightening_angle", "strength_settings_patterns#lightning");
        optgroup->append_single_option_line("infill_anchor_max", "strength_settings_infill#anchor");
        optgroup->append_single_option_line("infill_anchor", "strength_settings_infill#anchor");
        optgroup->append_single_option_line("internal_solid_infill_pattern", "strength_settings_infill#internal-solid-infill");
        optgroup->append_single_option_line("solid_infill_direction", "strength_settings_infill#direction");
        optgroup->append_single_option_line("solid_infill_rotate_template", "strength_settings_infill_rotation_template_metalanguage");
        optgroup->append_single_option_line("gap_fill_target", "strength_settings_infill#apply-gap-fill");
        optgroup->append_single_option_line("filter_out_gap_fill", "strength_settings_infill#filter-out-tiny-gaps");
        optgroup->append_single_option_line("separated_infills", "strength_settings_infill#separated-infills");
        optgroup->append_single_option_line("infill_wall_overlap", "strength_settings_infill#infill-wall-overlap");

        optgroup = page->new_optgroup(L("Advanced"), L"param_advanced");
        optgroup->append_single_option_line("align_infill_direction_to_model", "strength_settings_advanced#align-infill-direction-to-model");
        optgroup->append_single_option_line("extra_solid_infills", "strength_settings_infill#extra-solid-infill");
        optgroup->append_single_option_line("bridge_angle", "strength_settings_advanced#bridge-infill-direction");
        optgroup->append_single_option_line("internal_bridge_angle", "strength_settings_advanced#bridge-infill-direction"); // ORCA: Internal bridge angle override
        optgroup->append_single_option_line("relative_bridge_angle", "strength_settings_advanced#bridge-infill-direction");
        optgroup->append_single_option_line("minimum_sparse_infill_area", "strength_settings_advanced#minimum-sparse-infill-threshold");
        optgroup->append_single_option_line("infill_combination", "strength_settings_advanced#infill-combination");
        optgroup->append_single_option_line("infill_combination_max_layer_height", "strength_settings_advanced#max-layer-height");
        optgroup->append_single_option_line("detect_narrow_internal_solid_infill", "strength_settings_advanced#detect-narrow-internal-solid-infill");
        optgroup->append_single_option_line("ensure_vertical_shell_thickness", "strength_settings_advanced#ensure-vertical-shell-thickness");

    page = add_options_page(L("Speed"), "custom-gcode_speed"); // ORCA: icon only visible on placeholders
        if (m_type == Preset::TYPE_PRINT)
        {
            register_flow_variant_view(
                ConfigFlowDomain::Process,
                std::vector<PageShp>{page, m_pages.front()}, // and the copies on "Frequent"
                []() -> const std::vector<std::string>& { return process_flow_variant_options(); },
                [](const std::string& key) { return is_process_flow_variant_option(key); });
        }
        optgroup = page->new_optgroup(L("Initial layer speed"), L"param_speed_first", 15);
    optgroup->append_single_option_line("initial_layer_speed", "speed_settings_initial_layer_speed#initial-layer");
        optgroup->append_single_option_line("initial_layer_infill_speed", "speed_settings_initial_layer_speed#initial-layer-infill");
        optgroup->append_single_option_line("initial_layer_travel_speed", "speed_settings_initial_layer_speed#initial-layer-travel-speed");
        optgroup->append_single_option_line("slow_down_layers", "speed_settings_initial_layer_speed#number-of-slow-layers");
        optgroup = page->new_optgroup(L("Other layers speed"), L"param_speed", 15);
        optgroup->append_single_option_line("outer_wall_speed", "speed_settings_other_layers_speed#outer-wall");
        optgroup->append_single_option_line("inner_wall_speed", "speed_settings_other_layers_speed#inner-wall");
        optgroup->append_single_option_line("small_perimeter_speed", "speed_settings_other_layers_speed#small-perimeters");
        optgroup->append_single_option_line("small_perimeter_threshold", "speed_settings_other_layers_speed#small-perimeters-threshold");
        optgroup->append_single_option_line("sparse_infill_speed", "speed_settings_other_layers_speed#sparse-infill");
        optgroup->append_single_option_line("internal_solid_infill_speed", "speed_settings_other_layers_speed#internal-solid-infill");
        optgroup->append_single_option_line("top_surface_speed", "speed_settings_other_layers_speed#top-surface");
        optgroup->append_single_option_line("gap_infill_speed", "speed_settings_other_layers_speed#gap-infill");
        optgroup->append_single_option_line("ironing_speed", "speed_settings_other_layers_speed#ironing-speed");
        optgroup->append_single_option_line("support_speed", "speed_settings_other_layers_speed#support");
        optgroup->append_single_option_line("support_interface_speed", "speed_settings_other_layers_speed#support-interface");
        optgroup->append_single_option_line("small_support_perimeter_speed", "speed_settings_other_layers_speed#small-tree-support-perimeters");
        optgroup->append_single_option_line("small_support_perimeter_threshold", "speed_settings_other_layers_speed#small-tree-support-perimeters-threshold");
        // Bambu Studio 02.09.01.70 Tab.cpp:3285-3291: Speed > Other layers speed (Bambu puts them after its
        // overhang speed line, which has a group of its own here).
        optgroup->append_single_option_line("enable_height_slowdown");
        optgroup->append_single_option_line("slowdown_start_height");
        optgroup->append_single_option_line("slowdown_start_speed");
        optgroup->append_single_option_line("slowdown_start_acc");
        optgroup->append_single_option_line("slowdown_end_height");
        optgroup->append_single_option_line("slowdown_end_speed");
        optgroup->append_single_option_line("slowdown_end_acc");
        optgroup = page->new_optgroup(L("Overhang speed"), L"param_overhang_speed", 15);
        optgroup->append_single_option_line("enable_overhang_speed", "speed_settings_overhang_speed#slow-down-for-overhang");
        optgroup->append_single_option_line("slowdown_for_curled_perimeters", "speed_settings_overhang_speed#slow-down-for-curled-perimeters");
        optgroup->append_single_option_line("overhang_shadow_inner_wall");
        optgroup->append_single_option_line("overhang_shadow_speed_ratio");
        optgroup->append_single_option_line("overhang_shadow_distance");
        Line line = { L("Overhang speed"),
                              // xgettext:no-c-format, no-boost-format
                              L("Wall speeds by how much of the line width overhangs the layer below. Each value is the speed reached at that overhang. "
                                "In between, the speed changes gradually, starting from the normal wall speed at 10%. 0 means using the wall speed.\n\n"
                                "Curved is a separate speed for fully overhanging walls that are not one straight line. The whole wall prints at it, "
                                "and 0 leaves these walls at the speed they get without it.") };
        line.label_path = "slow-down-for-overhang";
        line.append_option(optgroup->get_option("overhang_1_4_speed"));
        line.append_option(optgroup->get_option("overhang_2_4_speed"));
        line.append_option(optgroup->get_option("overhang_3_4_speed"));
        line.append_option(optgroup->get_option("overhang_4_4_speed"));
        line.append_option(optgroup->get_option("overhang_totally_speed"));
        optgroup->append_line(line);
        optgroup->append_separator();
        line = { L("Bridge"), L("Set speed for external and internal bridges") };
        line.append_option(optgroup->get_option("bridge_speed"));
        line.append_option(optgroup->get_option("internal_bridge_speed"));
        optgroup->append_line(line);
        optgroup->append_single_option_line("wave_bridge_speed", "speed_settings_overhang_speed#bridge-speed");

        // Edge: layer-time speed smoothing. S1 UI stub — visibility of A/B vs C fields
        // is toggled in ConfigManipulation::toggle_print_fff_options.
        // Plan: 09-concept-layer-time-speed-smoothing.md
        // Edge: "Layer time control" (was "Layer time smoothing") also holds consistent layer time.
        optgroup = page->new_optgroup(L("Layer time control"), L"param_speed", 15);
        optgroup->append_single_option_line("layer_time_speed_smoothing");
        optgroup->append_single_option_line("layer_time_speed_max_variation");
        optgroup->append_single_option_line("layer_time_speed_max_speedup");
        optgroup->append_single_option_line("layer_time_speed_max_slowdown");
        optgroup->append_single_option_line("layer_time_speed_max_time_increase");
        optgroup->append_single_option_line("layer_time_speed_slowdown_scope");
        // Edge: consistent layer time (tests/design_consistent_layer_time.md, PR 2).
        optgroup->append_single_option_line("consistent_layer_time");
        optgroup->append_single_option_line("consistent_layer_time_target");
        optgroup->append_single_option_line("consistent_layer_time_auto_percentile");
        optgroup->append_single_option_line("consistent_layer_time_max_time_increase");
        optgroup->append_single_option_line("consistent_layer_time_tolerance");
        optgroup->append_single_option_line("consistent_layer_time_start_layer");
        optgroup->append_single_option_line("consistent_layer_time_max_speedup");
        optgroup->append_single_option_line("consistent_layer_time_max_slowdown");
        optgroup->append_single_option_line("consistent_layer_time_wait");
        optgroup->append_single_option_line("consistent_layer_time_wait_retract");
        // Edge (consistent layer time PR 8): the nozzle temperature dip during long waits (opt-in).
        optgroup->append_single_option_line("consistent_layer_time_dip");
        optgroup->append_single_option_line("consistent_layer_time_dip_min_wait");
        // Edge (consistent layer time PR 4): the time tower.
        optgroup->append_single_option_line("consistent_layer_time_tower");
        optgroup->append_single_option_line("consistent_layer_time_tower_loops");
        optgroup->append_single_option_line("consistent_layer_time_tower_min_speed");
        // Edge (consistent layer time PR 10): more sparse infill on short layers.
        optgroup->append_single_option_line("consistent_layer_time_infill_lines_max");
        optgroup->append_single_option_line("consistent_layer_time_infill_density_max");

        optgroup = page->new_optgroup(L("Travel speed"), L"param_travel_speed", 15);
        optgroup->append_single_option_line("travel_speed", "speed_settings_travel");

        optgroup = page->new_optgroup(L("Acceleration"), L"param_acceleration", 15);
        optgroup->append_single_option_line("default_acceleration", "speed_settings_acceleration#normal-printing");
        optgroup->append_single_option_line("outer_wall_acceleration", "speed_settings_acceleration#outer-wall");
        optgroup->append_single_option_line("inner_wall_acceleration", "speed_settings_acceleration#inner-wall");
        optgroup->append_single_option_line("bridge_acceleration", "speed_settings_acceleration#bridge");
        optgroup->append_single_option_line("overhang_ramp_acceleration");
        optgroup->append_single_option_line("sparse_infill_acceleration", "speed_settings_acceleration#sparse-infill");
        optgroup->append_single_option_line("internal_solid_infill_acceleration", "speed_settings_acceleration#internal-solid-infill");
        optgroup->append_single_option_line("initial_layer_acceleration", "speed_settings_acceleration#initial-layer");
        optgroup->append_single_option_line("first_layer_travel_acceleration", "speed_settings_acceleration#first-layer-travel");
        optgroup->append_single_option_line("initial_layer_travel_acceleration", "speed_settings_acceleration#first-layer-travel");
        optgroup->append_single_option_line("top_surface_acceleration", "speed_settings_acceleration#top-surface");
        optgroup->append_single_option_line("travel_acceleration", "speed_settings_acceleration#travel");
        optgroup->append_single_option_line("accel_to_decel_enable", "speed_settings_acceleration");
        optgroup->append_single_option_line("accel_to_decel_factor", "speed_settings_acceleration");

        optgroup = page->new_optgroup(L("Junction Deviation"), L"param_junction_deviation", 15);
        optgroup->append_single_option_line("default_junction_deviation", "speed_settings_jerk_xy#junction-deviation");

        optgroup = page->new_optgroup(L("Jerk(XY)"), L"param_jerk", 15);
        optgroup->append_single_option_line("default_jerk", "speed_settings_jerk_xy#default");
        optgroup->append_single_option_line("outer_wall_jerk", "speed_settings_jerk_xy#outer-wall");
        optgroup->append_single_option_line("inner_wall_jerk", "speed_settings_jerk_xy#inner-wall");
        optgroup->append_single_option_line("infill_jerk", "speed_settings_jerk_xy#infill");
        optgroup->append_single_option_line("top_surface_jerk", "speed_settings_jerk_xy#top-surface");
        optgroup->append_single_option_line("initial_layer_jerk", "speed_settings_jerk_xy#initial-layer");
        optgroup->append_single_option_line("first_layer_travel_jerk", "speed_settings_jerk_xy#first-layer-travel");
        optgroup->append_single_option_line("travel_jerk", "speed_settings_jerk_xy#travel");

        optgroup = page->new_optgroup(L("Advanced"), L"param_advanced", 15);
        optgroup->append_single_option_line("max_volumetric_extrusion_rate_slope", "speed_settings_advanced");
        optgroup->append_single_option_line("max_volumetric_extrusion_rate_slope_segment_length", "speed_settings_advanced");
        optgroup->append_single_option_line("extrusion_rate_smoothing_external_perimeter_only", "speed_settings_advanced");

    page = add_options_page(L("Support"), "custom-gcode_support"); // ORCA: icon only visible on placeholders
        // Ultra (support sets): a reusable, named snippet of the Support-category settings, saved
        // under <datadir>/user/<preset_folder>/support_set/. Applying one copies its values into
        // the edited process settings, which then show as modified exactly like a hand edit - a
        // set is deliberately not a preset. Only the process tab gets the row; the object/part
        // tabs derive from TabPrint and would inherit it (their build() prunes option-less lines,
        // but be explicit rather than rely on that).
        // docs/superpowers/plans/2026-09-02-support-sets-and-groups.md, Stage 1 §1.2.
        if (m_type == Preset::TYPE_PRINT) {
            optgroup = page->new_optgroup(L("Support set"), L"param_support");
            Line support_set_line = Line{ "", "" };
            support_set_line.full_width = 1;
            // line.widget (not an extra widget): the description-line path spans the group from its
            // left edge, where extra widgets are indented by the label column and clip on the right.
            support_set_line.widget = [this](wxWindow* parent) { return support_set_create_widget(parent); };
            optgroup->append_line(support_set_line);
        }
        optgroup = page->new_optgroup(L("Support"), L"param_support");
    optgroup->append_single_option_line("enable_support", "support_settings_support");
        optgroup->append_single_option_line("support_type", "support_settings_support#type");
        optgroup->append_single_option_line("support_style", "support_settings_support#style");
        optgroup->append_single_option_line("support_threshold_angle", "support_settings_support#threshold-angle");
        optgroup->append_single_option_line("support_threshold_overlap", "support_settings_support#threshold-overlap");
        optgroup->append_single_option_line("raft_first_layer_density", "support_settings_support#initial-layer-density");
        optgroup->append_single_option_line("raft_first_layer_expansion", "support_settings_support#initial-layer-expansion");
        optgroup->append_single_option_line("support_on_build_plate_only", "support_settings_support#on-build-plate-only");
        optgroup->append_single_option_line("support_critical_regions_only", "support_settings_support#support-critical-regions-only");
        optgroup->append_single_option_line("support_remove_small_overhang", "support_settings_support#remove-small-overhangs");
        //optgroup->append_single_option_line("enforce_support_layers", "support_settings_support");

        optgroup = page->new_optgroup(L("Raft"), L"param_raft");
        optgroup->append_single_option_line("raft_layers", "support_settings_raft");
        optgroup->append_single_option_line("raft_contact_distance", "support_settings_raft");
        optgroup->append_single_option_line("raft_expansion", "support_settings_raft");

        optgroup = page->new_optgroup(L("Support filament"), L"param_support_filament");
        optgroup->append_single_option_line("support_filament", "support_settings_filament#base");
        optgroup->append_single_option_line("support_interface_filament", "support_settings_filament#interface");
        // EdgeSlicer: the interface filament's temperature (design_support_upgrades_2026-11-14 1B).
        optgroup->append_single_option_line("support_interface_nozzle_temperature");
        // I3 fix: wire support_filament_matching into the GUI, mirroring Part
        // 1's brim_filament_source wiring at Tab.cpp:2650 (same pattern: no wiki
        // fragment yet, comAdvanced). Without this the setting was invisible/unsettable
        // in the GUI, blocking the plan's GUI validation - the only place the
        // cross-extruder path can fire (CLI collapses to one extruder per task-4).
        // v2.6: the option itself became a plain checkbox (was a manual/nearest_wall
        // enum) - no change needed here, append_single_option_line renders whatever
        // GUI widget the option's coType calls for.
        optgroup->append_single_option_line("support_filament_matching");
        optgroup->append_single_option_line("support_interface_not_for_body", "support_settings_filament#avoid-interface-filament-for-base");
        // EdgeSlicer: support interface interlock (woven band). Shown only with a separate interface
        // filament, see ConfigManipulation::toggle_print_fff_options.
        optgroup->append_single_option_line("support_interface_interlock");
        optgroup->append_single_option_line("support_interface_interlock_layers");
        optgroup->append_single_option_line("support_interface_interlock_beam_lines");

        // Support anchors (libslic3r/Support/SupportAnchors.hpp): interface tines in the top Z gap under a part the bed
        // does not hold (tests/design_support_anchor_tines.md, D15: own group after "Support filament").
        optgroup = page->new_optgroup(L("Support anchors"), L"param_support_filament");
        optgroup->append_single_option_line("support_anchors");
        optgroup->append_single_option_line("support_anchor_direction");
        optgroup->append_single_option_line("support_anchor_tip_diameter");
        optgroup->append_single_option_line("support_anchor_gap");
        optgroup->append_single_option_line("support_anchor_count");
        optgroup->append_single_option_line("support_anchor_spacing");

        optgroup = page->new_optgroup(L("Support ironing"), L"param_ironing");
        optgroup->append_single_option_line("support_ironing", "support_settings_ironing");
        optgroup->append_single_option_line("support_ironing_pattern", "support_settings_ironing#pattern");
        optgroup->append_single_option_line("support_ironing_flow", "support_settings_ironing#flow");
        optgroup->append_single_option_line("support_ironing_spacing", "support_settings_ironing#line-spacing");
        // Bambu Studio 2.9.1 (Tab.cpp:3352-3356).
        optgroup->append_single_option_line("support_ironing_speed", "support_settings_ironing");
        optgroup->append_single_option_line("support_ironing_inset", "support_settings_ironing");
        optgroup->append_single_option_line("support_ironing_direction", "support_settings_ironing");

        // Ultra (over-support surfaces): its own small group right under the support interface
        // settings, because that is what it is about - the object face that lands on the
        // interface, not a bridge.
        // docs/superpowers/specs/2026-09-05-over-support-surfaces.md
        optgroup = page->new_optgroup(L("Over-support surfaces"), L"param_advanced");
        optgroup->append_single_option_line("over_support_surfaces");
        optgroup->append_single_option_line("over_support_flow");
        optgroup->append_single_option_line("over_support_speed");

        //optgroup = page->new_optgroup(L("Options for support material and raft"));

        // Support
        optgroup = page->new_optgroup(L("Advanced"), L"param_advanced");
        optgroup->append_single_option_line("support_top_z_distance", "support_settings_advanced#z-distance");
        optgroup->append_single_option_line("support_bottom_z_distance", "support_settings_advanced#z-distance");
        optgroup->append_single_option_line("tree_support_wall_count", "support_settings_advanced#support-wall-loops");
        optgroup->append_single_option_line("support_base_pattern", "support_settings_advanced#base-pattern");
        optgroup->append_single_option_line("support_base_pattern_spacing", "support_settings_advanced#base-pattern-spacing");
        optgroup->append_single_option_line("support_angle", "support_settings_advanced#pattern-angle");
        optgroup->append_single_option_line("support_interface_top_layers", "support_settings_advanced#interface-layers");
        optgroup->append_single_option_line("support_interface_bottom_layers", "support_settings_advanced#interface-layers");
        optgroup->append_single_option_line("support_interface_pattern", "support_settings_advanced#interface-pattern");
        optgroup->append_single_option_line("support_interface_spacing", "support_settings_advanced#interface-spacing");
        optgroup->append_single_option_line("support_bottom_interface_spacing", "support_settings_advanced#interface-spacing");
        optgroup->append_single_option_line("support_expansion", "support_settings_advanced#normal-support-expansion");
        //optgroup->append_single_option_line("support_interface_loop_pattern", "support_settings_advanced");

        optgroup->append_single_option_line("support_object_xy_distance", "support_settings_advanced#supportobject-xy-distance");
        optgroup->append_single_option_line("top_z_overrides_xy_distance");
        optgroup->append_single_option_line("support_object_first_layer_gap", "support_settings_advanced#supportobject-first-layer-gap");
        optgroup->append_single_option_line("bridge_no_support", "support_settings_advanced#dont-support-bridges");
        optgroup->append_single_option_line("max_bridge_length", "support_settings_advanced");
        optgroup->append_single_option_line("independent_support_layer_height", "support_settings_advanced#independent-support-layer-height");

        optgroup = page->new_optgroup(L("Tree supports"), L"param_support_tree");
        optgroup->append_single_option_line("tree_support_tip_diameter", "support_settings_tree#tip-diameter");
        optgroup->append_single_option_line("tree_support_branch_distance", "support_settings_tree#branch-distance");
        optgroup->append_single_option_line("tree_support_branch_distance_organic", "support_settings_tree#branch-distance");
        optgroup->append_single_option_line("tree_support_top_rate", "support_settings_tree#branch-density");
        optgroup->append_single_option_line("tree_support_branch_diameter", "support_settings_tree#branch-diameter");
        optgroup->append_single_option_line("tree_support_branch_diameter_organic", "support_settings_tree#branch-diameter");
        optgroup->append_single_option_line("tree_support_branch_diameter_angle", "support_settings_tree#branch-diameter-angle");
        optgroup->append_single_option_line("tree_support_branch_angle", "support_settings_tree#branch-angle");
        optgroup->append_single_option_line("tree_support_branch_angle_organic", "support_settings_tree#branch-angle");
        optgroup->append_single_option_line("tree_support_angle_slow", "support_settings_tree#preferred-branch-angle");
        optgroup->append_single_option_line("tree_support_auto_brim", "support_settings_tree");
        optgroup->append_single_option_line("tree_support_brim_width", "support_settings_tree");

        // Side stabilizers: resin-style pinpoint struts on the sides of tall, thin parts
        // (libslic3r/Support/Stabilizers.hpp).
        optgroup = page->new_optgroup(L("Side stabilizers"), L"param_support_tree");
        optgroup->append_single_option_line("stabilizer_supports");
        optgroup->append_single_option_line("stabilizer_ring_spacing");
        optgroup->append_single_option_line("stabilizer_points_per_ring");
        optgroup->append_single_option_line("stabilizer_tip_diameter");
        optgroup->append_single_option_line("stabilizer_tip_gap");
        optgroup->append_single_option_line("stabilizer_pillar_diameter");
        optgroup->append_single_option_line("stabilizer_max_island_width");
        optgroup->append_single_option_line("stabilizer_pillar_base_diameter");
        optgroup->append_single_option_line("stabilizer_bracing");
        optgroup->append_single_option_line("stabilizer_brace_max_unbraced");
        optgroup->append_single_option_line("stabilizer_brace_max_span");
        optgroup->append_single_option_line("stabilizer_column_shape");
        optgroup->append_single_option_line("stabilizer_column_width");
        optgroup->append_single_option_line("stabilizer_column_length");
        optgroup->append_single_option_line("stabilizer_column_min_height");
        // Rib column shape: the tine comb (sway braces).
        optgroup->append_single_option_line("stabilizer_rib_tine_spacing");
        optgroup->append_single_option_line("stabilizer_rib_grip_from");
        optgroup->append_single_option_line("stabilizer_wall_loops");
        optgroup->append_single_option_line("stabilizer_infill_density");
        optgroup->append_single_option_line("stabilizer_infill_pattern");

        // Support fins: breakaway walls with one-layer tines beside a part printed tilted onto an edge
        // (libslic3r/Support/Fins.hpp).
        optgroup = page->new_optgroup(L("Support fins"), L"param_support_tree");
        optgroup->append_single_option_line("support_fins");
        optgroup->append_single_option_line("support_fin_thickness");
        optgroup->append_single_option_line("support_fin_depth");
        optgroup->append_single_option_line("support_fin_height");
        optgroup->append_single_option_line("support_fin_spacing");
        optgroup->append_single_option_line("support_fin_gap");
        optgroup->append_single_option_line("support_fin_tine_spacing");
        optgroup->append_single_option_line("support_fin_tine_depth");
        optgroup->append_single_option_line("support_fin_tine_base_rows");
        optgroup->append_single_option_line("support_fin_lean_side_only");
        // Overhang fin walls (libslic3r/Support/FinWalls.hpp): walls standing on the bed under overhangs, with the
        // fins' thickness, gap and tines.
        optgroup->append_single_option_line("support_fin_walls");
        optgroup->append_single_option_line("support_fin_wall_spacing");
        optgroup->append_single_option_line("support_fin_wall_cutouts");

    page = add_options_page(L("Multimaterial"), "custom-gcode_multi_material"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Prime tower"), L"param_tower");
        optgroup->append_single_option_line("enable_prime_tower", "multimaterial_settings_prime_tower");
        // "Use Bambu defaults" (tests/design_prime_tower_menu_rework.md 5): a labelled widget-only row, shown by
        // TabPrint::tower_defaults_update_row() on a Bambu printer with the tower on. Process tab only: the object / part
        // tabs derive from TabPrint, and their build() drops option-less rows anyway.
        if (m_type == Preset::TYPE_PRINT) {
            Line tower_defaults_line = Line{ TOWER_DEFAULTS_ROW_LABEL,
                                             L("Sets the prime tower settings of this process to Bambu Studio's defaults for the "
                                               "selected printer. Lists every change before applying it. Filament settings are not changed.") };
            tower_defaults_line.widget = [this](wxWindow* parent) { return tower_defaults_create_widget(parent); };
            // Owner 2026-11-25: not in Basic (widget-only rows otherwise show at every level).
            tower_defaults_line.widget_mode = comAdvanced;
            optgroup->append_line(tower_defaults_line);
        }
        optgroup->append_single_option_line("prime_tower_width", "multimaterial_settings_prime_tower#width");
        // Bambu Studio's purge mode (its PurgeModeDialog), directly above the prime volume it overrides in Saving mode.
        optgroup->append_single_option_line("prime_volume_mode", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_volume", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_brim_width", "multimaterial_settings_prime_tower#brim-width");
        optgroup->append_single_option_line("prime_tower_brim_chamfer", "multimaterial_settings_prime_tower#brim-chamfer");
        optgroup->append_single_option_line("prime_tower_brim_chamfer_max_width", "multimaterial_settings_prime_tower#brim-chamfer-max-width");
        optgroup->append_single_option_line("wipe_tower_rotation_angle", "multimaterial_settings_prime_tower#wipe-tower-rotation-angle");

        optgroup->append_single_option_line("wipe_tower_bridging", "multimaterial_settings_prime_tower#maximal-bridging-distance");
        optgroup->append_single_option_line("wipe_tower_extra_spacing", "multimaterial_settings_prime_tower#wipe-tower-purge-lines-spacing");
        // Edge: Type 2 material-category bands (ConfigManipulation shows it on WipeTower2 printers only).
        optgroup->append_single_option_line("wipe_tower_material_blocks", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("wipe_tower_extra_flow", "multimaterial_settings_prime_tower#extra-flow-for-purge");
        optgroup->append_single_option_line("wipe_tower_max_purge_speed", "multimaterial_settings_prime_tower#maximum-wipe-tower-print-speed");
        // Edge (tests/design_tower_only_flush.md): the chute flush on the tower; X1 / P1 / A1 families and H2S only (ConfigManipulation).
        optgroup->append_single_option_line("flush_into_prime_tower", "multimaterial_settings_prime_tower");
        // Edge (tests/spike_shared_tool_pass.md): on by default since S3; it applies to plates without a tower too, so it
        // is not hidden with the tower.
        optgroup->append_single_option_line("mixed_layering_shared_pass", "multimaterial_settings_prime_tower");
        // Bambu Studio 2.9.1 (Tab.cpp:3415-3419).
        optgroup->append_single_option_line("prime_tower_acceleration", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_line_width", "multimaterial_settings_prime_tower");
        // Orca #10780 / #15035: Type 1 tower block planner.
        optgroup->append_single_option_line("prime_tower_infill_gap", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_enable_framework", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_flat_ironing", "multimaterial_settings_prime_tower");
        // Bambu Studio 2.9.1 (Tab.cpp:3406-3430): H3C tower speed, tail slowdown, line ironing, side scrape.
        optgroup->append_single_option_line("prime_tower_line_ironing", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_ironing_speed", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_feedrate_factor", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_tail_speed_factor", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_tail_slowdown_volume", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_side_scrape", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_side_scrape_face", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_side_scrape_length", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_side_scrape_height", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_side_scrape_speed", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_side_scrape_wall_gap", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_side_scrape_point_spacing", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_side_scrape_along_length", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_wipe_speed", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("prime_tower_wipe_distance", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("wipe_tower_wall_type", "multimaterial_settings_prime_tower#wall-type");
        optgroup->append_single_option_line("wipe_tower_cone_angle", "multimaterial_settings_prime_tower#stabilization-cone-apex-angle");
        optgroup->append_single_option_line("wipe_tower_extra_rib_length", "multimaterial_settings_prime_tower#extra-rib-length");
        optgroup->append_single_option_line("wipe_tower_rib_width", "multimaterial_settings_prime_tower#rib-width");
        optgroup->append_single_option_line("wipe_tower_fillet_wall", "multimaterial_settings_prime_tower#fillet-wall");
        optgroup->append_single_option_line("wipe_tower_no_sparse_layers", "multimaterial_settings_prime_tower#no-sparse-layers");
        optgroup->append_single_option_line("wipe_tower_sparse_layers_combination", "multimaterial_settings_prime_tower#combine-sparse-layers");
        optgroup->append_single_option_line("wipe_tower_wall_gap", "multimaterial_settings_prime_tower#wall-gap");
        optgroup->append_single_option_line("wipe_tower_stagger_toolchange_start", "multimaterial_settings_prime_tower#stagger-toolchange-start");
        // Edge: the run-in is its own option beside the wall gap it needs, with its own trigger (tower interfaces or
        // nozzle changes), no longer only reachable through the interface options below.
        optgroup->append_single_option_line("wipe_tower_interface_run_in", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("wipe_tower_run_in_trigger", "multimaterial_settings_prime_tower");
        // Tower interface features: Bambu Studio 2.9.1's switch (Type 1 tower, contact layers), then the Edge options
        // (per-filament values on the filament Multimaterial page). Kept together for a later master toggle.
        optgroup->append_single_option_line("enable_tower_interface_features", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("enable_tower_interface_cooldown_during_tower", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("wipe_tower_interface_temp", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("wipe_tower_interface_extra_prime", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("wipe_tower_interface_trigger", "multimaterial_settings_prime_tower");
        optgroup->append_single_option_line("single_extruder_multi_material_priming", "multimaterial_settings_prime_tower");
        // H2 preload: only shown for dual-extruder Bambu machines (see ConfigManipulation).
        optgroup->append_single_option_line("preload_all_filaments", "multimaterial_settings_prime_tower");
        // Per-object prime towers (print by object; shown with the tower on).
        optgroup->append_single_option_line("prime_tower_per_object", "multimaterial_settings_prime_tower");
        // ... and an object's own opt-out (shown in the object settings only, see ConfigManipulation).
        optgroup->append_single_option_line("object_prime_tower", "multimaterial_settings_prime_tower");

        optgroup = page->new_optgroup(L("Filament for Features"), L"param_filament_for_features");
        optgroup->append_single_option_line("wall_filament", "multimaterial_settings_filament_for_features#walls");
        optgroup->append_single_option_line("outer_wall_filament", "multimaterial_settings_filament_for_features#walls");
        optgroup->append_single_option_line("sparse_infill_filament", "multimaterial_settings_filament_for_features#infill");
        optgroup->append_single_option_line("solid_infill_filament", "multimaterial_settings_filament_for_features#solid-infill");
        // EdgeSlicer surface filaments (0 = "Same as walls").
        optgroup->append_single_option_line("top_surface_filament", "multimaterial_settings_filament_for_features#solid-infill");
        optgroup->append_single_option_line("bottom_surface_filament", "multimaterial_settings_filament_for_features#solid-infill");
        // EdgeSlicer: 0 = "Same as the ironed surface".
        optgroup->append_single_option_line("ironing_filament", "multimaterial_settings_filament_for_features#solid-infill");
        // Orca #17655: the brim's own filament (0 = Default).
        optgroup->append_single_option_line("brim_filament_id", "multimaterial_settings_filament_for_features#brim");
        optgroup->append_single_option_line("wipe_tower_filament", "multimaterial_settings_filament_for_features#wipe-tower");

        optgroup = page->new_optgroup(L("Ooze prevention"), L"param_ooze_prevention");
        optgroup->append_single_option_line("ooze_prevention", "multimaterial_settings_ooze_prevention");
        optgroup->append_single_option_line("standby_temperature_delta", "multimaterial_settings_ooze_prevention#temperature-variation");
        optgroup->append_single_option_line("preheat_time", "multimaterial_settings_ooze_prevention#preheat-time");
        optgroup->append_single_option_line("preheat_steps", "multimaterial_settings_ooze_prevention#preheat-steps");
        optgroup->append_single_option_line("delta_temperature", "multimaterial_settings_ooze_prevention#delta-temperature");

        optgroup = page->new_optgroup(L("Flush options"), L"param_flush");
        optgroup->append_single_option_line("flush_into_infill", "multimaterial_settings_flush_options#flush-into-objects-infill");
        optgroup->append_single_option_line("flush_light_wall_protection");
        optgroup->append_single_option_line("flush_light_wall_depth");
        optgroup->append_single_option_line("flush_light_wall_brightness");
        optgroup->append_single_option_line("flush_into_objects", "multimaterial_settings_flush_options");
        optgroup->append_single_option_line("flush_into_support", "multimaterial_settings_flush_options#flush-into-objects-support");
        optgroup = page->new_optgroup(L("Advanced"), L"advanced");
        optgroup->append_single_option_line("interlocking_beam", "multimaterial_settings_advanced#interlocking-beam");
        optgroup->append_single_option_line("toolchange_ordering", "multimaterial_settings_advanced#toolchange-ordering");
        optgroup->append_single_option_line("toolchange_cyclic_order", "multimaterial_settings_advanced#toolchange-order");
        optgroup->append_single_option_line("toolchange_cyclic_first_layer", "multimaterial_settings_advanced#toolchange-order");
        optgroup->append_single_option_line("interface_shells", "multimaterial_settings_advanced#interface-shells");
        optgroup->append_single_option_line("enable_order_independent_overlap_carving", "multimaterial_settings_advanced#order-independent-overlap-carving");
        // Paint Depth Stage 1: paint_depth_mode/walls/mm supersede the old
        // mmu_segmented_region_max_width single-float control on this page (that key
        // stays defined - see PrintConfig.cpp - only for legacy project/preset parsing).
        optgroup->append_single_option_line("paint_depth_mode", "multimaterial_settings_advanced#paint-depth-mode");
        optgroup->append_single_option_line("paint_depth_walls", "multimaterial_settings_advanced#paint-depth-walls");
        optgroup->append_single_option_line("paint_depth_mm", "multimaterial_settings_advanced#paint-depth-distance");
        // Paint Depth Stage 2 (Task 3 item 2): only meaningful once paint depth is bounded
        // (see ConfigManipulation.cpp's update_print_fff_config, which greys this out in
        // "Unlimited" mode).
        optgroup->append_single_option_line("paint_infill_override", "multimaterial_settings_advanced#paint-sparse-infill");
        // Follow-up (item 1, shell-setting-and-gapfill-report.md): only meaningful once
        // paint depth is bounded, same greying condition as paint_infill_override above
        // (see ConfigManipulation.cpp's update_print_fff_config).
        optgroup->append_single_option_line("paint_depth_solid_interfaces", "multimaterial_settings_advanced#paint-depth-solid-interfaces");
        optgroup->append_single_option_line("mmu_segmented_region_interlocking_depth", "multimaterial_settings_advanced#interlocking-depth-of-segmented-region");
        optgroup->append_single_option_line("interlocking_beam_width", "multimaterial_settings_advanced#interlocking-beam-width");
        optgroup->append_single_option_line("interlocking_orientation", "multimaterial_settings_advanced#interlocking-direction");
        optgroup->append_single_option_line("interlocking_beam_layer_count", "multimaterial_settings_advanced#interlocking-beam-layers");
        optgroup->append_single_option_line("interlocking_depth", "multimaterial_settings_advanced#interlocking-depth");
        optgroup->append_single_option_line("interlocking_boundary_avoidance", "multimaterial_settings_advanced#interlocking-boundary-avoidance");

        optgroup = page->new_optgroup(L("Color Mixing (Experimental)"), L"param_mixed_color");
        optgroup->append_single_option_line("dithering_local_z_mode");
        {
            // Mixed color sublayer P2 (design_mixed_color_sublayer.md 3g): Bambu Studio's toggle (Quality > Layer height
            // there), kept in one place only, next to Subdivide Mix Layer. It is the default for mixed rows whose
            // sub-layer method is Auto; the row's own method (Edit Mix > Sub-layers) wins.
            Option sublayer = optgroup->get_option("enable_mixed_color_sublayer");
            sublayer.opt.label   = L("Mixed color sublayer (Bambu ratio)");
            sublayer.opt.tooltip = L("Print every layer of a mixed filament once per filament: Ratio makes one pass per colour, "
                                     "each as thick as that colour's share of the mix (Bambu Studio's mixed color sublayer). "
                                     "Subdivide Mix Layer instead prints thin passes clamped to the mixed filament height bounds.\n\n"
                                     "This is the default for mixed filaments whose sub-layer method is Auto. Subdivide Mix Layer "
                                     "takes precedence when both are enabled. On a single-nozzle printer every pass is a filament "
                                     "change with a flush.");
            optgroup->append_single_option_line(sublayer);
        }
        optgroup->append_single_option_line("dithering_local_z_whole_objects");
        optgroup->append_single_option_line("dithering_local_z_infill");

    page = add_options_page(L("Others"), "custom-gcode_other"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Skirt"), L"param_skirt");
optgroup->append_single_option_line("skirt_loops", "others_settings_skirt#loops");
        optgroup->append_single_option_line("skirt_type", "others_settings_skirt#type");
        optgroup->append_single_option_line("min_skirt_length", "others_settings_skirt#minimum-extrusion-length");
        optgroup->append_single_option_line("skirt_distance", "others_settings_skirt#distance");
        optgroup->append_single_option_line("skirt_start_angle", "others_settings_skirt#start-point");
        optgroup->append_single_option_line("skirt_speed", "others_settings_skirt#speed");
        optgroup->append_single_option_line("skirt_height", "others_settings_skirt#height");
        optgroup->append_single_option_line("draft_shield", "others_settings_skirt#shield");
        optgroup->append_single_option_line("single_loop_draft_shield", "others_settings_skirt#single-loop-after-first-layer");

        optgroup = page->new_optgroup(L("Brim"), L"param_adhension");
        optgroup->append_single_option_line("brim_type", "others_settings_brim#type");
        optgroup->append_single_option_line("brim_filament_source");
        optgroup->append_single_option_line("brim_width", "others_settings_brim#width");
        optgroup->append_single_option_line("brim_object_gap", "others_settings_brim#brim-object-gap");
        optgroup->append_single_option_line("brim_flow_ratio", "others_settings_brim#brim-flow-ratio");
        optgroup->append_single_option_line("brim_use_efc_outline", "others_settings_brim#brim-use-efc-outline");
        optgroup->append_single_option_line("combine_brims", "others_settings_brim#combine-brims");
        optgroup->append_single_option_line("brim_ears_max_angle", "others_settings_brim#ear-max-angle");
        optgroup->append_single_option_line("brim_ears_detection_length", "others_settings_brim#ear-detection-radius");
        optgroup->append_single_option_line("brim_ears_outer_only");
        // Brim fins (libslic3r/Support/BrimFins.hpp, tests/design_brim_upgrades.md 2.8): their own block, any brim type.
        optgroup->append_single_option_line("brim_fins");
        optgroup->append_single_option_line("brim_fin_radius");
        optgroup->append_single_option_line("brim_fin_height");
        optgroup->append_single_option_line("brim_fin_gap");
        optgroup->append_single_option_line("brim_fin_web_gap");
        optgroup->append_single_option_line("brim_fin_web_width");
        optgroup->append_single_option_line("brim_fin_web_layout");
        optgroup->append_single_option_line("brim_fin_web_offset");
        optgroup->append_single_option_line("brim_fin_corner_angle");
        optgroup->append_single_option_line("brim_fin_corner_radius");
        optgroup->append_single_option_line("brim_fin_count");

        optgroup = page->new_optgroup(L("Special mode"), L"param_special");
        optgroup->append_single_option_line("slicing_mode", "others_settings_special_mode#slicing-mode");
        optgroup->append_single_option_line("print_sequence", "others_settings_special_mode#print-sequence");
        optgroup->append_single_option_line("print_order", "others_settings_special_mode#intra-layer-order");
        optgroup->append_single_option_line("spiral_mode", "others_settings_special_mode#spiral-vase");
        optgroup->append_single_option_line("spiral_mode_smooth", "others_settings_special_mode#smooth-spiral");
        optgroup->append_single_option_line("spiral_mode_max_xy_smoothing", "others_settings_special_mode#max-xy-smoothing");
        optgroup->append_single_option_line("spiral_starting_flow_ratio", "others_settings_special_mode#spiral-starting-flow-ratio");
        optgroup->append_single_option_line("spiral_finishing_flow_ratio", "others_settings_special_mode#spiral-finishing-flow-ratio");

        optgroup->append_single_option_line("timelapse_type", "others_settings_special_mode#timelapse");

        optgroup = page->new_optgroup(L("Fuzzy Skin"), L"fuzzy_skin");
        optgroup->append_single_option_line("fuzzy_skin", "others_settings_fuzzy_skin");
        optgroup->append_single_option_line("fuzzy_skin_mode", "others_settings_fuzzy_skin#fuzzy-skin-mode");
        optgroup->append_single_option_line("fuzzy_skin_noise_type", "others_settings_fuzzy_skin#noise-type");
        optgroup->append_single_option_line("fuzzy_skin_point_distance", "others_settings_fuzzy_skin#point-distance");
        optgroup->append_single_option_line("fuzzy_skin_thickness", "others_settings_fuzzy_skin#skin-thickness");
        optgroup->append_single_option_line("fuzzy_skin_scale", "others_settings_fuzzy_skin#skin-feature-size");
        optgroup->append_single_option_line("fuzzy_skin_octaves", "others_settings_fuzzy_skin#skin-noise-octaves");
        optgroup->append_single_option_line("fuzzy_skin_persistence", "others_settings_fuzzy_skin#skin-noise-persistence");
        optgroup->append_single_option_line("fuzzy_skin_ripples_per_layer", "others_settings_fuzzy_skin#ripples-per-layer");
        optgroup->append_single_option_line("fuzzy_skin_ripple_offset", "others_settings_fuzzy_skin#ripple-offset");
        optgroup->append_single_option_line("fuzzy_skin_layers_between_ripple_offset", "others_settings_fuzzy_skin#layers-between-ripple-offset");
        optgroup->append_single_option_line("fuzzy_skin_first_layer", "others_settings_fuzzy_skin#apply-fuzzy-skin-to-first-layer");
        optgroup->append_single_option_line("fuzzy_skin_skip_overhangs", "others_settings_fuzzy_skin#skip-fuzzy-skin-on-overhangs");

        optgroup = page->new_optgroup(L("G-code output"), L"param_gcode");
        optgroup->append_single_option_line("reduce_infill_retraction_mode", "others_settings_g_code_output#reduce-infill-retraction");
        optgroup->append_single_option_line("gcode_add_line_number", "others_settings_g_code_output#add-line-number");
        optgroup->append_single_option_line("gcode_comments", "others_settings_g_code_output#verbose-g-code");
        optgroup->append_single_option_line("gcode_label_objects", "others_settings_g_code_output#label-objects");
        optgroup->append_single_option_line("exclude_object", "others_settings_g_code_output#exclude-objects");
        optgroup->append_single_option_line("exclude_object_tolerance", "others_settings_g_code_output#outline-tolerance");
        Option option = optgroup->get_option("filename_format");
        // option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.multiline = true;
        // option.opt.height = 5;
        optgroup->append_single_option_line(option, "others_settings_g_code_output#filename-format");

        optgroup = page->new_optgroup(L("Change extrusion role G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = [this](const t_config_option_key& opt_key) { edit_custom_gcode(opt_key); };
        option = optgroup->get_option("process_change_extrusion_role_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = 15;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Post-processing Scripts"), L"param_gcode", 0);
        option = optgroup->get_option("post_process");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = 15;
        optgroup->append_single_option_line(option, "others_settings_post_processing_scripts");

#ifdef EDGE_PYTHON_PLUGINS
        // Plugin picker (Orca 2.5): the pipeline plugins this process runs; empty = none.
        optgroup = page->new_optgroup(L("Slicing Pipeline Plugin"), L"param_gcode", 0);
        option = optgroup->get_option("slicing_pipeline_plugin");
        option.opt.full_width = true;
        optgroup->append_single_option_line(option);

        // Orca 2.5: Configure... opens the per-preset configuration of the pipeline plugins picked
        // above (print_plugin_config_overrides), falling back to each one's global configuration
        // (Home > Plugins > Config). Its own group: the one above hides its labels, and this row
        // needs its label and revert arrow.
        optgroup = page->new_optgroup(L("Plugin Configuration"), L"param_gcode");
        optgroup->append_single_option_line("print_plugin_config_overrides");
#endif

        optgroup = page->new_optgroup(L("Notes"), "note", 0);
        option = optgroup->get_option("notes");
        option.opt.full_width = true;
        option.opt.height = 25;//250;
        optgroup->append_single_option_line(option, "others_settings_notes");

    // Object filament overrides PR 1 (tests/design_object_filament_overrides.md): the filament travel values for
    // every object (the Process tab) or for one (the object's settings). -1 / Follow filament = the filament's own.
    page = add_options_page(L("Filament"), "custom-gcode_setting_override"); // ORCA: icon only visible on placeholders; short title, the object-list category and badge keep "Filament overrides"
        // The filament selector is object level only: on the Process tab the overrides apply to every filament.
        if (m_type == Preset::TYPE_MODEL) {
            optgroup = page->new_optgroup(L("Applies to"), L"param_retraction");
            optgroup->append_single_option_line("obj_override_filament");
        }
        optgroup = page->new_optgroup(L("Z-hop"), L"param_retraction");
        optgroup->append_single_option_line("obj_z_hop");
        optgroup->append_single_option_line("obj_z_hop_types");
        optgroup->append_single_option_line("obj_retract_lift_above");
        optgroup->append_single_option_line("obj_retract_lift_below");
        optgroup = page->new_optgroup(L("Retraction"), L"param_retraction");
        optgroup->append_single_option_line("obj_retraction_length");
        optgroup->append_single_option_line("obj_retraction_speed");
        optgroup->append_single_option_line("obj_deretraction_speed");
        optgroup->append_single_option_line("obj_retraction_minimum_travel");
        optgroup = page->new_optgroup(L("Wipe"), L"param_retraction");
        optgroup->append_single_option_line("obj_wipe");
        optgroup->append_single_option_line("obj_wipe_distance");
        optgroup->append_single_option_line("obj_retract_before_wipe");
        // PR 2 (Developer mode): the flow cap and a fixed pressure advance.
        optgroup = page->new_optgroup(L("Flow and pressure advance"), L"param_retraction");
        optgroup->append_single_option_line("obj_filament_max_volumetric_speed");
        optgroup->append_single_option_line("obj_pressure_advance");
        // PR 3 (Advanced mode): the part cooling fan and the auxiliary fans.
        optgroup = page->new_optgroup(L("Cooling"), L"param_cooling_fan");
        optgroup->append_single_option_line("obj_fan_min_speed");
        optgroup->append_single_option_line("obj_fan_max_speed");
        optgroup->append_single_option_line("obj_fan_cooling_layer_time");
        optgroup->append_single_option_line("obj_additional_cooling_fan_speed");
        optgroup->append_single_option_line("obj_optional_cooling_fan_speed");
        // PR 4: role fan speeds and the first layers' fan (Advanced), the layer-time slowdown (Developer).
        // PR 6: in a group of their own, so the part and auxiliary fans read as one block.
        optgroup = page->new_optgroup(L("Role fans and first layers"), L"param_cooling_fan");
        optgroup->append_single_option_line("obj_overhang_fan_threshold");
        optgroup->append_single_option_line("obj_overhang_fan_speed");
        optgroup->append_single_option_line("obj_internal_bridge_fan_speed");
        optgroup->append_single_option_line("obj_support_material_interface_fan_speed");
        optgroup->append_single_option_line("obj_ironing_fan_speed");
        optgroup->append_single_option_line("obj_close_fan_the_first_x_layers");
        optgroup->append_single_option_line("obj_full_fan_speed_layer");
        optgroup = page->new_optgroup(L("Layer time slowdown"), L"param_cooling_fan");
        optgroup->append_single_option_line("obj_slow_down_layer_time");
        optgroup->append_single_option_line("obj_slow_down_min_speed");
        optgroup->append_single_option_line("obj_dont_slow_down_outer_wall");
        optgroup->append_single_option_line("obj_slow_down_for_layer_cooling");
        // PR 5: the nozzle temperature delta (Advanced) and the in-layer opt-in (Developer).
        optgroup = page->new_optgroup(L("Temperature"), L"param_temperature");
        optgroup->append_single_option_line("obj_nozzle_temperature_delta");
        optgroup->append_single_option_line("obj_temperature_change_in_layers");

    // Orca: hide the dependencies tab for process for now. The UI is not ready yet.
    // page = add_options_page(L("Dependencies"), "param_profile_dependencies"); // icons ready
    //     optgroup = page->new_optgroup(L("Profile dependencies"), "param_profile_dependencies"); // icons ready

    //     create_line_with_widget(optgroup.get(), "compatible_printers", "", [this](wxWindow* parent) {
    //         return compatible_widget_create(parent, m_compatible_printers);
    //     });

    //     option = optgroup->get_option("compatible_printers_condition");
    //     option.opt.full_width = true;
    //     optgroup->append_single_option_line(option);

    //     build_preset_description_line(optgroup.get());

    if (m_type == Preset::TYPE_PRINT)
        update_frequent_page();
}

// Reload current config (aka presets->edited_preset->config) into the UI fields.
void TabPrint::reload_config()
{
    refresh_flow_variant_view();
    this->compatible_widget_reload(m_compatible_printers);
    Tab::reload_config();
}

// ---- Per-nozzle process P8: [Plate] [T1 0.4] [T2 0.6] ... at the top of the Process tab ---------------------------

static wxString plate_field_mark() { return " (" + _L("Plate") + ")"; }

void TabPrint::create_tool_selector()
{
    if (m_type != Preset::TYPE_PRINT || m_tool_panel != nullptr || m_main_sizer == nullptr)
        return;
    m_tool_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
    m_tool_panel->SetBackgroundColour(m_top_panel != nullptr ? m_top_panel->GetBackgroundColour() : *wxWHITE);
    auto* vsizer = new wxBoxSizer(wxVERTICAL);
    m_tool_row   = new wxBoxSizer(wxHORIZONTAL);
    vsizer->Add(m_tool_row, 0, wxEXPAND | wxTOP, FromDIP(SidebarLayout::ROW_GAP));
    // An icon in the preset row, before the search: a line of its own for one button is too much.
    m_tool_expand_btn = new ScalableButton(m_top_panel, wxID_ANY, "process_per_nozzle");
    m_tool_expand_btn->SetName(_L("Process per nozzle"));
    m_tool_expand_btn->SetToolTip(_L("Process per nozzle") + dots + "\n" +
                                  _L("Give each nozzle a process profile of its own: walls, infill, line widths, speeds and the other "
                                     "settings that can differ per nozzle. Layer height, supports, prime tower and the other plate-wide "
                                     "settings stay shared."));
    m_tool_expand_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        m_tools_expanded = true;
        wxGetApp().CallAfter([this]() { refresh_tool_selector(); toggle_options(); });
    });
    m_tool_expand_btn->Hide();
    m_scaled_buttons.push_back(m_tool_expand_btn);
    for (size_t i = 0; i < m_top_sizer->GetItemCount(); ++i)
        if (m_top_sizer->GetItem(i)->GetWindow() == m_btn_search) {
            m_top_sizer->Insert(i, m_tool_expand_btn, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(SidebarProps::IconSpacing()));
            break;
        }
    // The chips (nozzle strip design 4.4): one per selector entry, wrapping onto another row rather than clipping or turning
    // into a drop-down list. A chip's click picks its entry after the click event.
    m_tool_chips = new NozzleChipRow(m_tool_panel);
    m_tool_chips->on_pick = [this](int index) {
        const int tool = index <= 0 || size_t(index - 1) >= m_tool_ids.size() ? -1 : int(m_tool_ids[size_t(index - 1)]);
        wxGetApp().CallAfter([this, tool]() { show_tool(tool); });
    };
    // The chips wrapped onto more (or fewer) rows: the whole header grows or shrinks, not only this panel.
    m_tool_chips->on_height_changed = [this]() { relayout_tool_selector(true); };
    m_tool_chips->Hide();
    m_tool_row->Add(m_tool_chips, 1, wxALIGN_CENTER_VERTICAL);
    // Per-nozzle process P9 (owner hand test 2026-11-02): the way back. One process for every nozzle again: the per-nozzle choices
    // and changes of this project go (after a confirm) and the selector folds back to the "Process per nozzle..." button.
    m_tool_collapse_btn = new Button(m_tool_panel, _L("Use one process"));
    m_tool_collapse_btn->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    m_tool_collapse_btn->SetToolTip(_L("Print every nozzle with the plate's process again: the processes chosen per nozzle (or rack slot) and "
                                       "their changes in this project are removed. Nozzles of another size still get a process of their size."));
    m_tool_collapse_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        wxGetApp().CallAfter([this]() { use_one_process(); });
    });
    m_tool_collapse_icon = new ScalableButton(m_tool_panel, wxID_ANY, "reset_gray");
    m_tool_collapse_icon->SetMinSize(FromDIP(wxSize(SidebarLayout::ICON_BTN, SidebarLayout::ICON_BTN)));
    m_tool_collapse_icon->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        wxGetApp().CallAfter([this]() { use_one_process(); });
    });
    m_scaled_buttons.push_back(m_tool_collapse_icon);
    // At the end of the chips' line: as text while every chip fits beside it, else as the icon (fit_tool_row).
    m_tool_row->Add(m_tool_collapse_btn, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(SidebarProps::ElementSpacing()));
    m_tool_row->Add(m_tool_collapse_icon, 0, wxALIGN_TOP | wxLEFT, FromDIP(SidebarProps::ElementSpacing()));
    m_tool_collapse_btn->Hide();
    m_tool_collapse_icon->Hide();
    m_tool_panel->Bind(wxEVT_SIZE, [this](wxSizeEvent &e) {
        e.Skip();
        fit_tool_row();
    });
    m_tool_note = new wxStaticText(m_tool_panel, wxID_ANY, wxEmptyString);
    m_tool_note->SetFont(Label::Body_12);
    m_tool_note->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#6B6B6B")));
    m_tool_note->SetMinSize(wxSize(FromDIP(40), -1));
    vsizer->Add(m_tool_note, 0, wxEXPAND | wxTOP, FromDIP(4));
    m_tool_panel->SetSizer(vsizer);
    // First in the tab: the selector leads, the preset combo below it shows the selected entry's profile.
    m_main_sizer->Insert(0, m_tool_panel, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(SidebarLayout::SIDE_MARGIN));
    m_tool_panel->Hide();
}

std::vector<wxString> TabPrint::tool_selector_labels() const
{
    std::vector<wxString> labels;
    if (m_type != Preset::TYPE_PRINT || m_preset_bundle == nullptr)
        return labels;
    const DynamicPrintConfig printer = m_preset_bundle->printer_config_with_project_sizes(); // P7: the project's sizes
    if (!supports_nozzle_processes(printer))
        return labels;
    // Nozzle strip design 4.4: "0.4 Std" with the strip's tiles of the entry ("L", "R1-R5", "T3") beside it; the same
    // vocabulary as the sidebar's tiles and the filament badges.
    const NozzleStripInput             in    = current_nozzle_strip_input();
    const std::vector<NozzleStripTile> tiles = nozzle_strip_tiles(in);
    labels.push_back(_L("Plate"));
    for (size_t tool : m_preset_bundle->nozzle_selector_tools()) {
        const PresetBundle::NozzleToolRef ref = m_preset_bundle->nozzle_tool_ref(tool);
        if (!ref.valid)
            continue;
        // H3C slot process groups: a slot tool's chip shows its own tile, a size group's the tiles not split off it.
        const NozzleChip chip = nozzle_chip_for(tiles, ref.extruder, ref.diameter, ref.rack_slot,
                                                m_preset_bundle->nozzle_split_rack_slots(ref.extruder));
        labels.push_back(from_u8(chip.size + " " + chip.flow) + "\t" + from_u8(chip.tiles));
    }
    return labels;
}

bool TabPrint::tool_selector_expanded() const
{
    if (m_preset_bundle == nullptr)
        return false;
    if (m_tools_expanded || m_preset_bundle->nozzle_tool_view() >= 0)
        return true;
    // Collapsed (owner design G) while every nozzle has the same size and follows the plate's process unchanged.
    const std::vector<double> nozzles = m_preset_bundle->effective_nozzle_diameters();
    if (has_mixed_nozzle_diameters(nozzles))
        return true;
    // P9: every tool, rack slots included (a rack of mixed sizes, a slot with its own process).
    for (size_t e : m_preset_bundle->nozzle_selector_tools()) {
        if (const PresetBundle::NozzleToolRef ref = m_preset_bundle->nozzle_tool_ref(e); ref.valid && !nozzles.empty() &&
                                                                                         !same_nozzle_diameter(ref.diameter, nozzles.front()))
            return true;
        const PresetBundle::NozzleToolProcess info = m_preset_bundle->nozzle_tool_process_info(e);
        if (info.kind != PresetBundle::NozzleToolProcessKind::FollowsPlate || info.edited)
            return true;
    }
    return false;
}

void TabPrint::refresh_tool_selector()
{
    if (m_type != Preset::TYPE_PRINT)
        return;
    create_tool_selector();
    if (m_tool_panel == nullptr || m_preset_bundle == nullptr)
        return;
    const std::vector<wxString> labels = tool_selector_labels();
    const bool                  available = !labels.empty();
    // Owner hand test 2026-11-06 (H3C): what is shown before this refresh. When it changes (the chips and "Reset choices" come
    // or go as a filament moves to a nozzle of another size), the header changes height and the sidebar is laid out again.
    auto shown_state = [this]() {
        return std::array<bool, 4>{ m_tool_panel->IsShown(), m_tool_chips != nullptr && m_tool_chips->IsShown(),
                                    m_tool_expand_btn != nullptr && m_tool_expand_btn->IsShown(),
                                    m_tool_collapse_btn != nullptr && (m_tool_collapse_btn->IsShown() || m_tool_collapse_icon->IsShown()) };
    };
    const std::array<bool, 4> shown_before = shown_state();
    // P9: the tool of each entry after Plate.
    std::vector<size_t> tool_ids = available ? m_preset_bundle->nozzle_selector_tools() : std::vector<size_t>();
    tool_ids.resize(labels.empty() ? 0 : labels.size() - 1);
    auto position_of = [&tool_ids](int view) {
        if (view < 0)
            return 0;
        const auto it = std::find(tool_ids.begin(), tool_ids.end(), size_t(view));
        return it == tool_ids.end() ? -1 : int(it - tool_ids.begin()) + 1;
    };
    // The shown tool went away (another printer, fewer tools): back to the Plate.
    if (const int view = m_preset_bundle->nozzle_tool_view(); view >= 0 && (!available || position_of(view) < 0)) {
        m_preset_bundle->end_nozzle_tool_view();
        load_current_preset();
    }
    if (!available)
        m_tools_expanded = false;
    const bool expanded = available && tool_selector_expanded();
    if (labels != m_tool_labels || tool_ids != m_tool_ids) {
        m_tool_labels = labels;
        m_tool_ids    = tool_ids;
    }
    // Nozzle strip design 4.4: one chip per entry ("0.4 Std" + its tiles), wrapping instead of turning into a list (P9's clipping
    // fix). Tooltips as before: what each entry prints with.
    if (m_tool_chips != nullptr) {
        using Kind = PresetBundle::NozzleToolProcessKind;
        std::vector<NozzleChipView> chips;
        for (size_t i = 0; i < m_tool_labels.size(); ++i) {
            NozzleChipView chip;
            const wxString label = m_tool_labels[i];
            const int      tab   = label.Find('\t');
            chip.label           = tab == wxNOT_FOUND ? label : label.Left(size_t(tab));
            chip.tools           = tab == wxNOT_FOUND ? wxString() : label.Mid(size_t(tab) + 1);
            if (i == 0) {
                chip.tooltip = _L("Settings shared by all nozzles");
            } else if (i - 1 < m_tool_ids.size()) {
                const PresetBundle::NozzleToolProcess info = m_preset_bundle->nozzle_tool_process_info(m_tool_ids[i - 1]);
                chip.tooltip = from_u8(m_preset_bundle->nozzle_tool_name(m_tool_ids[i - 1])) + "\n" +
                               (info.kind == Kind::FollowsPlate ? _L("The plate's process") :
                                info.kind == Kind::Missing      ? _L("No process fits this nozzle size") :
                                                                  from_u8(info.name));
                if (info.kind == Kind::AutoPicked)
                    chip.tooltip += "\n" + _L("Picked for its size");
                chip.edited  = info.edited && info.kind != Kind::Missing;
                chip.missing = info.kind == Kind::Missing;
                if (chip.edited)
                    chip.tooltip += "\n" + _L("Changed in this project");
            }
            chips.push_back(chip);
        }
        m_tool_chips->set_chips(chips, std::max(0, position_of(m_preset_bundle->nozzle_tool_view())));
        m_tool_chips->Show(available && expanded);
    }
    m_tool_expand_btn->Show(available && !expanded);
    // P9: the way back, while the selector is open.
    if (m_tool_collapse_btn != nullptr)
    {
        // P9: with nozzles of different sizes the selector stays (each size needs its own process): the button only resets choices.
        const bool mixed = tool_sizes_mixed();
        const bool any   = m_preset_bundle->nozzle_process_choices_set();
        m_tool_collapse_btn->SetLabel(mixed ? _L("Reset choices") : _L("Use one process"));
        m_tool_collapse_btn->Enable(!mixed || any);
        m_tool_collapse_btn->SetToolTip(mixed ? _L("Nozzles have different sizes - each size needs its own process. This resets the processes "
                                                   "chosen per nozzle and their changes.") :
                                                _L("Print every nozzle with the plate's process again."));
        m_tool_collapse_icon->Enable(!mixed || any);
        m_tool_collapse_icon->SetToolTip(m_tool_collapse_btn->GetLabel() + "\n" + m_tool_collapse_btn->GetToolTipText());
        fit_tool_row();
    }
    // Owner hand test 2026-11-01: no help text under the selector; each button's tooltip says what it prints with.
    m_tool_note->Hide();
    m_tool_panel->Show(available && expanded);
    mark_plate_fields(m_preset_bundle->nozzle_tool_view() >= 0);
    relayout_tool_selector(shown_state() != shown_before);
}

void TabPrint::fit_tool_row()
{
    if (m_tool_collapse_icon == nullptr)
        return;
    const bool open = m_tool_chips->IsShown();
    const bool text = m_tool_panel->GetClientSize().x >=
                      m_tool_chips->one_row_width() + FromDIP(SidebarProps::ElementSpacing()) + m_tool_collapse_btn->GetBestSize().x;
    if (m_tool_collapse_btn->IsShown() == (open && text) && m_tool_collapse_icon->IsShown() == (open && !text))
        return;
    m_tool_collapse_btn->Show(open && text);
    m_tool_collapse_icon->Show(open && !text);
    m_tool_panel->Layout();
}

void TabPrint::relayout_tool_selector(bool header_changed)
{
    if (m_tool_panel == nullptr)
        return;
    m_top_panel->Layout(); // "Process per nozzle..." came or went
    // InvalidateBestSize runs up the parent chain, so the Tab's best height follows the panel's (taller with the chips, back
    // to the preset combo's height without them).
    m_tool_panel->InvalidateBestSize();
    m_tool_panel->Layout();
    Layout();
    if (!header_changed)
        return;
    // The Tab sits at its best height in the ParamsPanel's sizer: a Layout() of the Tab alone keeps its old height, so the
    // preset combo and page tabs were pushed out of view (chips shown) or a gap stayed (chips hidden) until the Global /
    // Objects switch laid the sidebar out. Do that layout here.
    if (wxWindow *parent = GetParent(); parent != nullptr) {
        parent->InvalidateBestSize();
        parent->Layout();
    }
    if (wxGetApp().plater() != nullptr && GetParent() == wxGetApp().params_panel())
        wxGetApp().sidebar().relayout_params_section();
    Refresh();
}

void TabPrint::use_one_process()
{
    if (m_preset_bundle == nullptr)
        return;
    // Owner hand test 2026-11-02: with nozzles of different sizes one process cannot print them all (each size keeps its own), so
    // the button only resets the choices then, and says so. Short texts.
    const bool     mixed = tool_sizes_mixed();
    const wxString title = mixed ? _L("Reset choices") : _L("Use one process");
    MessageDialog  dlg(wxGetApp().mainframe,
                       mixed ? _L("Reset the processes chosen per nozzle and their changes?") : _L("Use the plate's process for every nozzle?"),
                       title, wxICON_QUESTION | wxYES_NO);
    dlg.SetButtonLabel(wxID_YES, title);
    dlg.SetButtonLabel(wxID_NO, _L("Cancel"));
    // NO is the harmless answer (MessageDialog answers YES for a phone / agent request): a remote YES only clears choices.
    if (dlg.ShowModal() != wxID_YES)
        return;
    show_tool(-1);
    m_preset_bundle->clear_nozzle_processes();
    m_tools_expanded = false;
    BOOST_LOG_TRIVIAL(info) << "per-nozzle process P9: one process for every nozzle again (per-nozzle choices and changes cleared)";
    // Owner bug 2026-12-14: the Plate's process now prints every nozzle. Made for another size than the project's nozzles (a 0.4
    // process on an H2D set to two 0.8), it is replaced by one of their size, with a notification, as a nozzle size change does.
    if (wxGetApp().plater() != nullptr)
        wxGetApp().plater()->replace_incompatible_nozzle_processes();
    refresh_tool_selector();
    toggle_options();
    if (wxGetApp().plater() != nullptr) {
        wxGetApp().plater()->update_project_dirty_from_presets();
        wxGetApp().plater()->on_config_change(m_preset_bundle->full_config());
    }
}

bool TabPrint::tool_sizes_mixed() const
{
    if (m_preset_bundle == nullptr)
        return false;
    // Different nozzle sizes on the extruders, or a rack with other sizes (size tools).
    const std::vector<double> nozzles = m_preset_bundle->effective_nozzle_diameters();
    if (has_mixed_nozzle_diameters(nozzles))
        return true;
    // H3C slot process groups: a slot split off for its pin or its nozzle type has the extruder's size; only another size counts.
    for (size_t tool = nozzles.size(); tool < m_preset_bundle->nozzle_tool_count(); ++tool)
        if (const PresetBundle::NozzleToolRef ref = m_preset_bundle->nozzle_tool_ref(tool);
            ref.valid && ref.extruder < nozzles.size() && !same_nozzle_diameter(ref.diameter, nozzles[ref.extruder]))
            return true;
    return false;
}

std::string TabPrint::shown_tool_id() const
{
    if (m_preset_bundle == nullptr || m_preset_bundle->nozzle_tool_view() < 0)
        return std::string();
    const PresetBundle::NozzleToolRef ref = m_preset_bundle->nozzle_tool_ref(size_t(m_preset_bundle->nozzle_tool_view()));
    return ref.valid ? ref.id : std::string();
}

void TabPrint::show_tool_by_id(const std::string& id)
{
    if (m_preset_bundle == nullptr || id.empty())
        return;
    if (const int tool = m_preset_bundle->nozzle_tool_index(id); tool >= 0) {
        BOOST_LOG_TRIVIAL(info) << "per-nozzle process P9: showing " << id << " again after the refresh";
        show_tool(tool);
    }
}

bool TabPrint::show_tool(int extruder)
{
    if (m_type != Preset::TYPE_PRINT || m_preset_bundle == nullptr)
        return false;
    if (extruder == m_preset_bundle->nozzle_tool_view())
        return true;
    if (extruder < 0)
        m_preset_bundle->end_nozzle_tool_view();
    else if (!m_preset_bundle->begin_nozzle_tool_view(size_t(extruder))) {
        refresh_tool_selector();
        return false;
    }
    // The tool's profile (or the plate's again) is now the selected and edited process: reload everything from it.
    load_current_preset();
    refresh_tool_selector();
    if (wxGetApp().plater() != nullptr)
        wxGetApp().plater()->update_project_dirty_from_presets();
    return true;
}

void TabPrint::mark_plate_fields(bool on)
{
    if (on == m_tool_marks_shown)
        return;
    m_tool_marks_shown = on;
    const wxString mark = plate_field_mark();
    for (const PageShp& page : m_pages)
        for (const ConfigOptionsGroupShp& group : page->m_optgroups) {
            bool changed = false;
            for (const auto& option : group->opt_map()) {
                if (!is_plate_process_option(option.second.first))
                    continue;
                Line* line = group->get_line(option.first);
                if (line == nullptr || line->label.IsEmpty())
                    continue;
                const bool marked = line->label.EndsWith(mark);
                if (on && !marked)
                    line->set_label(line->label + mark);
                else if (!on && marked)
                    line->set_label(line->label.Left(line->label.length() - mark.length()));
                changed |= on != marked;
            }
            if (changed && group->custom_ctrl != nullptr)
                group->custom_ctrl->Refresh();
        }
}

void TabPrint::apply_tool_field_states()
{
    // Owner model (hand test 2026-11-04, H2C): Plate is the base layer and every setting on it is editable; a nozzle chip is an
    // override layered over it (nozzle_tool_process: the tool's own changes over its profile, the plate's for a tool that
    // follows the plate). P8 greyed every per-tool key on Plate while the selector was open - speeds, widths and every region
    // setting (walls, seams, wipe, bridges, overhangs, ironing, infill, top / bottom, flow ratios) - which locked most of
    // Quality and Strength. "Can be overridden by a chip" is not "locked on Plate": nothing is greyed here any more. The
    // Speed page's own per-nozzle split (disable_fields_of_nozzle_process) is a different rule and stays.
}

// ---------------------------------------------------------------------------------------------
// Ultra (support sets): the "Support set" row at the top of the Support page.
// docs/superpowers/plans/2026-09-02-support-sets-and-groups.md, Stage 1 §1.2.
// ---------------------------------------------------------------------------------------------

std::string TabPrint::support_set_selected_name() const
{
    if (m_support_set_combo == nullptr)
        return std::string();
    const int sel = m_support_set_combo->GetSelection();
    if (sel <= 0 || size_t(sel) >= m_support_set_names.size())
        return std::string();
    return m_support_set_names[size_t(sel)];
}

DynamicPrintConfig TabPrint::support_set_filament_config() const
{
    // resolve_interface_filament() reads exactly two vectors; hand it those rather than a whole
    // config, so the pure helper's inputs stay obvious.
    DynamicPrintConfig cfg;
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return cfg;
    const DynamicPrintConfig full = bundle->full_config();
    for (const char* key : { "filament_type", "filament_soluble" })
        if (const ConfigOption* opt = full.option(key); opt != nullptr)
            cfg.set_key_value(key, opt->clone());
    return cfg;
}

void TabPrint::support_set_set_note(const wxString& text, bool is_warning)
{
    if (m_support_set_note == nullptr)
        return;
    m_support_set_note->SetLabel(text);
    m_support_set_note->SetForegroundColour(is_warning ? wxColour("#ED6B21")
                                                       : wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    m_support_set_note->Show(!text.IsEmpty());
    apply_folds();
    if (m_support_set_note->GetParent() != nullptr)
        m_support_set_note->GetParent()->Layout();
}

void TabPrint::update_optional_rows()
{
    Tab::update_optional_rows();
    if (m_support_set_note != nullptr) {
        m_support_set_note->Show(!m_support_set_note->GetLabel().IsEmpty());
        apply_folds();
    }
}

void TabPrint::support_set_update_buttons()
{
    const std::string name = support_set_selected_name();
    const SupportSet* set  = name.empty() ? nullptr : SupportSetStore::instance().find(name);
    if (m_support_set_apply  != nullptr) m_support_set_apply->Enable(set != nullptr);
    // The pencil needs a set to open; saving over a shared set is allowed and simply writes the
    // user's own copy (SupportSetStore::save always writes into dir()), so Edit follows Apply.
    if (m_support_set_edit   != nullptr) m_support_set_edit->Enable(set != nullptr);
    // A set read from the shared "default" folder can be applied and copied but not deleted.
    const bool editable = set != nullptr && !set->read_only;
    if (m_support_set_delete != nullptr) m_support_set_delete->Enable(editable);
}

void TabPrint::support_set_reload_list(const std::string& select_name)
{
    if (m_support_set_combo == nullptr)
        return;
    // The store lives in libslic3r and cannot reach the running AppConfig, so hand it the
    // per-account preset folder the same way PresetBundle::load_user_presets picks it.
    SupportSetStore::set_preset_folder(wxGetApp().app_config != nullptr ? wxGetApp().app_config->get("preset_folder")
                                                                       : std::string());
    SupportSetStore& store = SupportSetStore::instance();
    store.reload();

    m_support_set_names.clear();
    m_support_set_combo->Clear();
    m_support_set_combo->Append(_L("- none -"));
    m_support_set_names.emplace_back();
    int select = 0;
    for (const SupportSet& set : store.list()) {
        wxString label = from_u8(set.name);
        if (set.read_only)
            label += " " + _L("(shared)");
        m_support_set_combo->Append(label);
        m_support_set_names.emplace_back(set.name);
        if (set.name == select_name)
            select = int(m_support_set_names.size()) - 1;
    }
    m_support_set_combo->SetSelection(select);
    support_set_update_buttons();
}

void TabPrint::on_support_set_apply()
{
    const std::string name = support_set_selected_name();
    const SupportSet* set  = name.empty() ? nullptr : SupportSetStore::instance().find(name);
    if (set == nullptr)
        return;

    DynamicPrintConfig delta;
    std::string        warning;
    support_set_apply_to(*set, delta, support_set_filament_config(), &warning);

    // Tab::load_config() diffs first and only marks the tab dirty when something changed, so work
    // out beforehand whether this is a no-op: applying a set that already matches is correct but
    // looks broken without a word (plan R1.2). One load_config call, so ConfigManipulation's
    // toggles settle once (plan R1.3).
    const bool changed = !m_config->diff(delta).empty();
    this->load_config(delta);

    wxString note;
    if (!warning.empty())
        note = from_u8(warning);
    else if (changed)
        note = format_wxstr(_L("Applied \"%1%\". The process preset now shows as modified."), from_u8(set->name));
    else
        note = format_wxstr(_L("\"%1%\" is already applied; nothing changed."), from_u8(set->name));
    support_set_set_note(note, !warning.empty());
}

void TabPrint::on_support_set_save_as()
{
    wxTextEntryDialog dlg(this, _L("Name for this support set:"), _L("Save support set"),
                          from_u8(support_set_selected_name()));
    if (dlg.ShowModal() != wxID_OK)
        return;
    wxString entered = dlg.GetValue();
    entered.Trim(true).Trim(false);
    const std::string name = into_u8(entered);
    if (name.empty())
        return;

    SupportSetStore& store = SupportSetStore::instance();
    if (const SupportSet* existing = store.find(name); existing != nullptr) {
        if (existing->read_only) {
            MessageDialog(this, format_wxstr(_L("\"%1%\" is shared with every account on this computer. "
                                                "Saving will create your own copy, which hides the shared one."),
                                             from_u8(name)),
                          _L("Save support set"), wxICON_INFORMATION | wxOK).ShowModal();
        } else {
            MessageDialog confirm(this, format_wxstr(_L("A support set named \"%1%\" already exists. Replace it?"),
                                                     from_u8(name)),
                                  _L("Save support set"), wxICON_WARNING | wxYES_NO);
            if (confirm.ShowModal() != wxID_YES)
                return;
        }
    }

    // The process config alone has no filament_type / filament_soluble, and the reverse map needs
    // them to turn the current support_interface_filament slot back into a portable type.
    DynamicPrintConfig cfg = *m_config;
    cfg.apply(support_set_filament_config());
    SupportSet set = support_set_from_config(cfg, name);

    std::string err;
    if (!store.save(set, &err)) {
        MessageDialog(this, from_u8(err), _L("Save support set"), wxICON_ERROR | wxOK).ShowModal();
        return;
    }
    support_set_reload_list(name);
    support_set_set_note(format_wxstr(_L("Saved \"%1%\"."), from_u8(name)), false);
}

// The pop-out set editor. It edits the FILE, never the project: SupportSetEditDialog drives its
// own DynamicPrintConfig, so nothing here goes near m_config or Tab::load_config. Putting a set
// to work stays where it was - "Apply" on this row, "Re-apply set" in the Support groups window.
void TabPrint::on_support_set_edit()
{
    const std::string name = support_set_selected_name();
    const SupportSet* set  = name.empty() ? nullptr : SupportSetStore::instance().find(name);
    if (set == nullptr)
        return;
    // By value: the store's vector is rebuilt by every reload() and the dialog outlives that.
    const SupportSet before = *set;

    SupportSetEditDialog dlg(this, before, support_set_filament_config());
    if (dlg.ShowModal() != wxID_OK)
        return;

    // Save writes straight back to the same name, with no name prompt - renaming a set is what
    // the save icon does, under another name. SupportSetStore::save() decides where the file
    // goes: a shared set is shadowed by the account's own copy rather than edited in place.
    if (before.read_only)
        MessageDialog(this, format_wxstr(_L("\"%1%\" is shared with every account on this computer. "
                                            "Saving your changes creates your own copy, which hides the shared one."),
                                         from_u8(name)),
                      _L("Edit support set"), wxICON_INFORMATION | wxOK).ShowModal();

    std::string err;
    if (!SupportSetStore::instance().save(dlg.edited_set(), &err)) {
        MessageDialog(this, from_u8(err), _L("Edit support set"), wxICON_ERROR | wxOK).ShowModal();
        return;
    }
    support_set_reload_list(name);
    // "Apply to Groups" (owner decision for #1337, ticked by default): put the saved values to work
    // on every group that uses this set, in every object - what "Re-apply set" in the Support groups
    // window does for one group, under one undo snapshot, and assign_support_group() re-slices.
    if (dlg.apply_to_groups() && wxGetApp().plater() != nullptr) {
        const std::vector<ModelVolume*> volumes = support_set_group_volumes(wxGetApp().plater()->model(), name);
        if (!volumes.empty()) {
            std::string warning;
            const DynamicPrintConfig values = support_set_values_by_name(name, &warning);
            assign_support_group(volumes, name, &values, "Support set applied to groups");
            if (!warning.empty())
                MessageDialog(this, from_u8(warning), _L("Edit support set"), wxICON_INFORMATION | wxOK).ShowModal();
            support_set_set_note(format_wxstr(_L("Saved changes to \"%1%\" and applied them to the groups that use it."),
                                              from_u8(name)), false);
            return;
        }
    }
    // A group references its set by name and shows "(modified)" when the parts no longer match
    // the set's values; those values just changed, so an open window has to look again.
    support_groups_dialog_refresh();
    support_set_set_note(format_wxstr(_L("Saved changes to \"%1%\". The current project is unchanged - "
                                         "use Apply to put them to work."), from_u8(name)), false);
}

// The Support groups window belongs to an object, not to the process preset, so the row's Groups
// button has to pick one: whatever the user has highlighted, else the first object that actually
// has parts to group. The window itself is the same singleton the object context menu opens.
void TabPrint::on_support_set_groups()
{
    ModelObject* target = nullptr;
    if (const std::vector<ModelVolume*> parts = selected_part_volumes(); !parts.empty())
        target = parts.front()->get_object();
    else if (ObjectList* list = wxGetApp().obj_list(); list != nullptr) {
        const int obj_idx = list->get_selected_obj_idx();
        if (obj_idx >= 0)
            target = list->object(obj_idx);
    }
    if (target == nullptr && wxGetApp().plater() != nullptr) {
        ModelObject* first = nullptr;
        for (ModelObject* object : wxGetApp().plater()->model().objects) {
            if (object == nullptr)
                continue;
            if (first == nullptr)
                first = object;
            size_t parts = 0;
            for (const ModelVolume* volume : object->volumes)
                if (volume != nullptr && volume->is_model_part())
                    ++ parts;
            if (parts > 1) {
                target = object;
                break;
            }
        }
        if (target == nullptr)
            target = first;
    }
    if (target == nullptr) {
        support_set_set_note(_L("Load an object first: support groups are made from an object's parts."), true);
        return;
    }
    support_set_set_note(wxEmptyString, false);
    open_support_groups_dialog(wxGetApp().plater(), target);
}

void TabPrint::on_support_set_delete()
{
    const std::string name = support_set_selected_name();
    if (name.empty())
        return;
    MessageDialog confirm(this, format_wxstr(_L("Delete the support set \"%1%\"? "
                                                "Settings already applied to a project are not affected."),
                                             from_u8(name)),
                          _L("Delete support set"), wxICON_WARNING | wxYES_NO);
    if (confirm.ShowModal() != wxID_YES)
        return;

    std::string err;
    if (!SupportSetStore::instance().remove(name, &err)) {
        MessageDialog(this, from_u8(err), _L("Delete support set"), wxICON_ERROR | wxOK).ShowModal();
        return;
    }
    support_set_reload_list();
    support_set_set_note(format_wxstr(_L("Deleted \"%1%\"."), from_u8(name)), false);
}

wxSizer* TabPrint::support_set_create_widget(wxWindow* parent)
{
    const int em = em_unit(parent);

    // The combo takes the whole row; the buttons sit underneath it - Apply and the three
    // preset-row icons on the left, Groups pushed out to the right edge.
    auto* vsizer = new wxBoxSizer(wxVERTICAL);
    auto* hsizer = new wxBoxSizer(wxHORIZONTAL);

    m_support_set_combo = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                       wxSize(20 * em, -1), 0, nullptr, wxCB_READONLY);
    m_support_set_combo->SetToolTip(_L("A saved set of support settings. Applying one copies its values into "
                                       "the current process settings, which then show as modified."));
    m_support_set_combo->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& evt) {
        evt.Skip();
        support_set_update_buttons();
        support_set_set_note(wxEmptyString, false);
    });
    vsizer->Add(m_support_set_combo, 0, wxEXPAND);

    // The fork's themed buttons for the two that stay text (Confirm for the one that changes the
    // project's settings, Regular for the one that only opens a window).
    auto add_text_button = [this, parent](Button** btn, const wxString& label, const wxString& tip,
                                          ButtonStyle style, void (TabPrint::*handler)()) {
        *btn = new Button(parent, label);
        (*btn)->SetStyle(style, ButtonType::Compact);
        (*btn)->SetToolTip(tip);
        (*btn)->Bind(wxEVT_BUTTON, [this, handler](wxCommandEvent&) { (this->*handler)(); });
    };
    // Edit / Save / Delete are the very icons the preset row above uses - "edit" is the pencil,
    // "save" the floppy disk, "cross" the boxed minus that is this slicer's delete (see
    // m_btn_save_preset / m_btn_delete_preset in Tab::create_preset_tab). add_scaled_button gives
    // them the tab's own ScalableBitmap sizing, its greyed-out disabled bitmap and its dark-mode
    // redraw; clear_pages() takes them back out of m_scaled_buttons when the page goes.
    auto add_icon_button = [this, parent, em, hsizer](ScalableButton** btn, const std::string& icon,
                                                     const wxString& tip, void (TabPrint::*handler)()) {
        add_scaled_button(parent, btn, icon);
        (*btn)->SetToolTip(tip);
        (*btn)->Bind(wxEVT_BUTTON, [this, handler](wxCommandEvent&) { (this->*handler)(); });
        hsizer->Add(*btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT | wxTOP, em / 2);
    };

    add_text_button(&m_support_set_apply, _L("Apply"),
                    _L("Copy this set's values into the current process settings"),
                    ButtonStyle::Confirm, &TabPrint::on_support_set_apply);
    hsizer->Add(m_support_set_apply, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT | wxTOP, em / 2);

    add_icon_button(&m_support_set_edit, "edit",
                    _L("Edit the selected support set. The current project is not changed."),
                    &TabPrint::on_support_set_edit);
    add_icon_button(&m_support_set_save, "save",
                    _L("Save the current support settings as a support set"),
                    &TabPrint::on_support_set_save_as);
    add_icon_button(&m_support_set_delete, "cross",
                    _L("Delete the selected support set"),
                    &TabPrint::on_support_set_delete);

    // Groups sits at the right edge of the full-width row, away from the set buttons: it acts on
    // the object, not on the set.
    hsizer->AddStretchSpacer(1);
    add_text_button(&m_support_set_groups, _L("Groups"),
                    _L("Open the Support groups window for the selected object"),
                    ButtonStyle::Confirm, &TabPrint::on_support_set_groups); // green like Apply, the user's call
    hsizer->Add(m_support_set_groups, 0, wxALIGN_CENTER_VERTICAL | wxTOP, em / 2);

    m_support_set_note = new wxStaticText(parent, wxID_ANY, wxEmptyString);
    m_support_set_note->SetFont(wxGetApp().normal_font());
    m_support_set_note->Hide();

    vsizer->Add(hsizer, 0, wxEXPAND);
    vsizer->Add(m_support_set_note, 0, wxEXPAND | wxTOP, em / 2);

    // One directory scan when the page is built. Refreshing again happens on page activation and
    // after every save/rename/delete - never from update(), which runs inside settings-change
    // scopes (a phone API request among them) where blocking file I/O does not belong.
    support_set_reload_list();
    m_support_set_page_was_active = true;
    return vsizer;
}

// ---------------------------------------------------------------------------------------------
// "Use Bambu defaults": the button row in the Prime tower group of the Multimaterial page.
// tests/design_prime_tower_menu_rework.md section 5 (owner, 2026-11-16: the button only).
// ---------------------------------------------------------------------------------------------

wxSizer* TabPrint::tower_defaults_create_widget(wxWindow* parent)
{
    auto* sizer  = new wxBoxSizer(wxHORIZONTAL);
    auto* button = new Button(parent, _L("Use Bambu defaults"));
    m_tower_defaults_btn = button;
    tower_defaults_size_button();
    button->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        // After the click, as the Extruder page's "Extruder settings" button does: the dialog and the reload run outside
        // the button's own event.
        wxGetApp().CallAfter([this]() { on_tower_defaults(); });
    });
    sizer->Add(button, 0, wxALIGN_CENTER_VERTICAL);
    return sizer;
}

void TabPrint::tower_defaults_size_button()
{
    auto* button = dynamic_cast<Button*>(m_tower_defaults_btn.get());
    if (button == nullptr)
        return;
    // The house style for a button next to parameter boxes (as the Dependencies and ramming "Set..." buttons): Body_14,
    // 26 DIP high, the theme's regular colours. Re-applied on DPI and theme changes, which is where it reads the theme.
    button->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);
    // That style is a fixed 120 x 26 DIP box, which clipped "Use Bambu defaults" (owner hand test of #1080) and would clip
    // longer translations. Size it to its label plus the Choice / Expanded buttons' 12 DIP side padding, never narrower
    // than the option fields in the column below (Field::def_width_wider() em, the Width field), keeping the 26 DIP height.
    button->SetPaddingSize(button->FromDIP(wxSize(12, 0)));
    wxSize size = button->GetMinSize(); // label + padding, at least 120 x 26 DIP (Button::messureSize)
    size.SetWidth(std::max(size.GetWidth(), Field::def_width_wider() * em_unit(button->GetParent())));
    button->SetMinSize(size);
    button->SetSize(button->GetMinSize());
}

void TabPrint::msw_rescale()
{
    // Before the option groups re-position their controls (Tab::msw_rescale -> Page::msw_rescale).
    tower_defaults_size_button();
    Tab::msw_rescale();
}

void TabPrint::sys_color_changed()
{
    tower_defaults_size_button(); // the style's colours depend on the theme
    Tab::sys_color_changed();
}

Line* TabPrint::tower_defaults_line()
{
    if (m_type != Preset::TYPE_PRINT || m_active_page == nullptr)
        return nullptr;
    const wxString label = _(TOWER_DEFAULTS_ROW_LABEL);
    for (const ConfigOptionsGroupShp& group : m_active_page->m_optgroups)
        for (const Line& line : group->get_lines())
            // Only a widget-only row: an option row with the same label (none today) is never taken for it.
            if (!line.is_separator() && line.get_options().empty() && line.widget != nullptr && line.label == label)
                return const_cast<Line*>(&line);
    return nullptr;
}

const Preset* TabPrint::tower_defaults_source() const
{
    if (m_presets == nullptr || m_preset_bundle == nullptr)
        return nullptr;
    if (const Preset* parent = m_presets->get_selected_preset_parent(); parent != nullptr && parent->is_system)
        return parent;
    // A detached user process (no system parent): the printer's own default process, if it is a system preset.
    const DynamicPrintConfig& printer = m_preset_bundle->printers.get_edited_preset().config;
    if (const ConfigOptionString* name = printer.option<ConfigOptionString>("default_print_profile"); name != nullptr && !name->value.empty())
        if (const Preset* preset = m_presets->find_preset(name->value, false); preset != nullptr && preset->is_system)
            return preset;
    return nullptr;
}

void TabPrint::tower_defaults_update_row()
{
    Line* line = tower_defaults_line();
    if (line == nullptr) // not this tab, or not the Multimaterial page
        return;
    const bool is_bbl    = m_preset_bundle != nullptr && m_preset_bundle->is_bbl_vendor();
    const bool tower_on  = m_config != nullptr && m_config->has("enable_prime_tower") && m_config->opt_bool("enable_prime_tower");
    line->toggle_visible = PrimeTowerDefaults::offered(is_bbl, tower_on);

    wxWindow* btn = m_tower_defaults_btn; // null once the page's controls are gone
    if (btn == nullptr)
        return;
    // A nozzle's own process (the per-nozzle selector or a nozzle chip) is not what the system preset describes.
    const bool nozzle_view = !selected_nozzle_process().empty() || (m_preset_bundle != nullptr && m_preset_bundle->nozzle_tool_view() >= 0);
    const Preset* source   = nozzle_view ? nullptr : tower_defaults_source();
    btn->Enable(source != nullptr);
    if (nozzle_view)
        btn->SetToolTip(_L("Not available while a nozzle's own process is shown. Show the plate's process first."));
    else if (source == nullptr)
        btn->SetToolTip(_L("No Bambu system process was found for this preset or printer, so there are no defaults to apply."));
    else
        btn->SetToolTip(format_wxstr(_L("Set the prime tower settings to Bambu Studio's defaults, taken from \"%1%\". "
                                                         "Filament settings are not changed."), from_u8(source->name)));
}

// One value as the confirm dialog shows it: an enum by its label, a bool as On / Off, a number with its unit.
static wxString tower_default_value_text(const ConfigOptionDef* def, const ConfigOption* opt)
{
    if (opt == nullptr)
        return wxEmptyString;
    if (opt->type() == coBool)
        return opt->getBool() ? _L("On") : _L("Off");
    const std::string value = opt->serialize();
    if (opt->type() == coEnum && def != nullptr) {
        for (size_t i = 0; i < def->enum_values.size() && i < def->enum_labels.size(); ++i)
            if (def->enum_values[i] == value)
                return _(def->enum_labels[i]);
        return from_u8(value);
    }
    wxString text = from_u8(value);
    const bool plain_number = opt->type() == coFloat || opt->type() == coInt || opt->type() == coFloats || opt->type() == coInts;
    if (plain_number && def != nullptr && !def->sidetext.empty())
        text += " " + _(def->sidetext);
    return text;
}

void TabPrint::on_tower_defaults()
{
    if (m_type != Preset::TYPE_PRINT || m_config == nullptr)
        return;
    const Preset* source = tower_defaults_source();
    if (source == nullptr || !selected_nozzle_process().empty() || (m_preset_bundle != nullptr && m_preset_bundle->nozzle_tool_view() >= 0))
        return; // the button is disabled then; the click was queued before the state changed

    const DynamicPrintConfig         defaults = PrimeTowerDefaults::bambu_tower_defaults(source->config);
    const std::vector<std::string>   changed  = PrimeTowerDefaults::changed_keys(*m_config, defaults);
    const wxString                   title    = _L("Use Bambu defaults");
    if (changed.empty()) {
        MessageDialog(this, _L("The prime tower already uses Bambu's defaults."), title, wxOK | wxICON_INFORMATION).ShowModal();
        return;
    }

    wxString msg = format_wxstr(_L("Set the prime tower to Bambu Studio's defaults for this printer, taken from \"%1%\"?"),
                                from_u8(source->name));
    msg += "\n\n" + _L("These process settings will change:") + "\n";
    bool wall_type_changes = false;
    for (const std::string& key : changed) {
        const ConfigOptionDef* def   = print_config_def.get(key);
        const wxString         label = def != nullptr && !def->label.empty() ? _(def->label) : from_u8(key);
        msg += "- " + label + ": " + tower_default_value_text(def, m_config->option(key)) + " -> " +
               tower_default_value_text(def, defaults.option(key)) + "\n";
        wall_type_changes |= key == "wipe_tower_wall_type";
    }
    if (wall_type_changes)
        msg += "\n" + _L("Wall type becomes Rib, Bambu Studio's default: the tower gets four ribs and a nearly square "
                         "cross-section, so its shape and its footprint on the plate change.");
    msg += "\n\n" + _L("Filament settings (for example the tower interface temperature and the prime volume) are not changed.");
    msg += "\n" + _L("There is no undo: each changed setting gets a revert arrow, and discarding the process changes "
                     "goes back too.");

    MessageDialog dlg(this, msg, title, wxOK | wxCANCEL | wxICON_QUESTION);
    dlg.SetButtonLabel(wxID_OK, _L("Apply"), true);
    if (dlg.ShowModal() != wxID_OK)
        return;

    // Only the changed keys, in one load_config() call: it marks the preset and each changed row as modified (revert
    // arrows) and runs update() once, as the support sets and the 3D view's tower move do.
    this->load_config(PrimeTowerDefaults::changes_to_apply(*m_config, defaults));
    // Rows the new values show or hide (the rib rows after Wall type = Rib), as on_value_change() does.
    if (m_active_page)
        m_active_page->update_visibility(view_filter(), true);
}

wxSizer* TabPrint::fine_detail_note_create_widget(wxWindow* parent)
{
    auto* vsizer = new wxBoxSizer(wxVERTICAL);
    // One short fixed line, so the page never changes height; the live paragraph is its hover text.
    m_fine_detail_note = new wxStaticText(parent, wxID_ANY, _L("(i) Values on this printer: hover for details"));
    m_fine_detail_note->SetName(_L("Values on this printer"));
    m_fine_detail_note->SetFont(wxGetApp().normal_font());
    vsizer->Add(m_fine_detail_note, 0, wxEXPAND);
    update_fine_detail_note();
    return vsizer;
}

// EdgeSlicer, Fine detail P1: the Thin features percent values in millimetres for the printer's smallest nozzle, and the
// width each prints as at the process layer height (what the preview's Line width view shows).
void TabPrint::update_fine_detail_note()
{
    if (m_fine_detail_note == nullptr || m_config == nullptr || m_preset_bundle == nullptr)
        return;
    PrintConfig printer;
    printer.apply(m_preset_bundle->printers.get_edited_preset().config, true);
    const double nozzle = min_physical_nozzle_diameter(printer);
    const FineDetail::Millimetres mm = FineDetail::millimetres(*m_config, nozzle);
    const bool arachne = m_config->has("wall_generator") &&
                         m_config->opt_enum<PerimeterGeneratorType>("wall_generator") == PerimeterGeneratorType::Arachne;
    auto f2   = [](double v) { return wxString::Format("%.2f", v); };
    auto line = [&mm](double spacing) { return FineDetail::line_width(spacing, mm.layer_height); };

    wxString text = wxString::Format(_L("On this printer (%s mm nozzle, %s mm layers):"), f2(mm.nozzle), f2(mm.layer_height));
    if (arachne) {
        text += "\n" + wxString::Format(_L("Skip features thinner than: %s mm."), f2(mm.skip_thinner_than));
        text += "\n" + wxString::Format(_L("Thinnest line: %s mm, printed as a %s mm line."), f2(mm.thinnest_line), f2(line(mm.thinnest_line)));
        text += "\n" + wxString::Format(_L("Thinnest line, first layer: %s mm."), f2(mm.thinnest_line_first_layer));
        if (mm.fine_detail_line > 0.)
            text += "\n" + wxString::Format(_L("Fine detail: thin features down to a %s mm line, skipped under %s mm."),
                                            f2(line(mm.fine_detail_line)), f2(mm.fine_detail_skip));
        text += "\n" + wxString::Format(_L("Odd / even wall minimums: %s / %s mm."), f2(mm.odd_minimum), f2(mm.even_minimum));
    } else if (mm.fine_detail_line > 0.) {
        text += "\n" + _L("Classic walls: Fine detail prints thin parts as one line of their own width, from a third of the nozzle.");
    } else {
        text += "\n" + _L("Classic walls: these settings are for Arachne; turn on Fine detail or Detect thin wall to print thin parts.");
    }
    // The paragraph is the hover text (live: nozzle, layer height, wall generator and level), also the help text a
    // screen reader can read; the visible line stays one line long.
    if (m_fine_detail_note->GetHelpText() == text)
        return;
    m_fine_detail_note->SetHelpText(text);
    m_fine_detail_note->SetToolTip(text);
}

void TabPrint::update_description_lines()
{
    Tab::update_description_lines();

    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptSLA)
        return;

    update_fine_detail_note();

    if (m_active_page && m_active_page->title() == "Layers and perimeters" &&
        m_recommended_thin_wall_thickness_description_line && m_top_bottom_shell_thickness_explanation)
    {
        m_recommended_thin_wall_thickness_description_line->SetText(
            from_u8(PresetHints::recommended_thin_wall_thickness(*m_preset_bundle)));
        m_top_bottom_shell_thickness_explanation->SetText(
            from_u8(PresetHints::top_bottom_shell_thickness_explanation(*m_preset_bundle)));
    }

    // Ultra (support sets): rescan the folder when the Support page *becomes* the active one, so
    // a set saved elsewhere shows up, without scanning on every update().
    const bool on_support_page = m_active_page && m_active_page->title() == "Support";
    if (on_support_page && !m_support_set_page_was_active && m_support_set_combo != nullptr)
        support_set_reload_list(support_set_selected_name());
    m_support_set_page_was_active = on_support_page;
}

void TabPrint::toggle_options()
{
    if (!m_active_page) return;
    // BBS: whether the preset is Bambu Lab printer
    if (m_preset_bundle) {
        bool is_BBL_printer = wxGetApp().preset_bundle->is_bbl_vendor();
        m_config_manipulation.set_is_BBL_Printer(is_BBL_printer);
    }

    // Per-nozzle process P1: fields a nozzle's own process greyed out come back first.
    enable_fields_of_nozzle_process();
    m_config_manipulation.toggle_print_fff_options(m_config, m_type < Preset::TYPE_COUNT, flow_variant_view_index());

    if (m_type == Preset::TYPE_PLATE) {
        // Orca #15916: the plate bed type is editable only when the printer takes per-plate bed types
        // (Edge: the U1 takes its three plates).
        toggle_option("curr_bed_type", PlateBedTypes::supports_bed_type_choice(PlateBedTypes::allowed_bed_types(
                                           m_preset_bundle->printers.get_edited_preset().config, m_preset_bundle->is_bbl_vendor())));
        // Mixed color sublayer P2 (Bambu Studio TabPrintPlate::update_mixed_filament_seq_state, Tab.cpp:4227): a Ratio
        // row orders its own passes inside every layer, so the plate's first / other layer sequences are locked while
        // any mixed row prints as Ratio.
        const bool ratio_rows = MixedSublayerUi::any_ratio_row(m_preset_bundle->mixed_filaments, MixedSublayerUi::process_defaults(*m_preset_bundle));
        toggle_option("first_layer_sequence_choice", !ratio_rows);
        toggle_option("other_layers_sequence_choice", !ratio_rows);
    }

    Field *field = m_active_page->get_field("support_style");
    auto   support_type = m_config->opt_enum<SupportType>("support_type");
    if (auto choice = dynamic_cast<Choice*>(field)) {
        auto def = print_config_def.get("support_style");
        std::vector<int> enum_set_normal = {smsDefault, smsGrid, smsSnug };
        std::vector<int> enum_set_tree   = { smsDefault, smsTreeSlim, smsTreeStrong, smsTreeHybrid, smsTreeOrganic };
        auto &           set             = is_tree(support_type) ? enum_set_tree : enum_set_normal;
        auto &           opt             = const_cast<ConfigOptionDef &>(field->m_opt);
        auto             cb              = dynamic_cast<ComboBox *>(choice->window);
        auto             n               = cb->GetValue();
        opt.enum_values.clear();
        opt.enum_labels.clear();
        cb->Clear();
        for (auto i : set) {
            opt.enum_values.push_back(def->enum_values[i]);
            opt.enum_labels.push_back(def->enum_labels[i]);
            cb->Append(_(def->enum_labels[i]));
        }
        cb->SetValue(n);
        // The stale label (e.g. a tree style left over after support_type changed while support
        // is disabled) may not exist in the rebuilt list; GetValue()/SetValue() then leaves the
        // selection invalid, and Choice::get_value would index enum_values out of bounds.
        if (cb->GetSelection() == wxNOT_FOUND && cb->GetCount() > 0)
            cb->SetSelection(0);
    }

    // Keep plate bed-type list in sync with currently selected printer.
    if (m_type == Preset::TYPE_PLATE && m_active_page->title() == L("Plate Settings")) {
        Field* bed_type_field = m_active_page->get_field("curr_bed_type");
        if (auto bed_type_choice = dynamic_cast<Choice*>(bed_type_field)) {
            auto bed_type_cb = dynamic_cast<ComboBox*>(bed_type_choice->window);
            auto bed_type_def = print_config_def.get("curr_bed_type");
            if (bed_type_cb && bed_type_def) {
                const Preset& printer_preset = m_preset_bundle->printers.get_selected_preset();
                auto printer_cfg = m_preset_bundle->printers.get_edited_preset().config;
                bool is_snapmaker_u1 = boost::icontains(printer_preset.name, "Snapmaker U1");
                if (auto printer_model_opt = printer_cfg.option<ConfigOptionString>("printer_model")) {
                    const std::string printer_model = printer_model_opt->value;
                    is_snapmaker_u1 = is_snapmaker_u1 || (boost::icontains(printer_model, "Snapmaker") && boost::icontains(printer_model, "U1"));
                }
                bool support_multi_bed_types = false;
                if (auto support_multi_bed_types_opt = printer_cfg.option<ConfigOptionBool>("support_multi_bed_types")) {
                    support_multi_bed_types = support_multi_bed_types_opt->value;
                }

                auto& opt = const_cast<ConfigOptionDef&>(bed_type_field->m_opt);
                opt.enum_values.clear();
                opt.enum_labels.clear();

                const std::vector<std::string>* target_values = &bed_type_def->enum_values;
                const std::vector<std::string>* target_labels = &bed_type_def->enum_labels;
                if (is_snapmaker_u1) {
                    if (support_multi_bed_types) {
                        target_values = &bed_type_def->enum_values_ex;
                        target_labels = &bed_type_def->enum_labels_ex;
                    } else {
                        target_values = &bed_type_def->enum_values_u1;
                        target_labels = &bed_type_def->enum_labels_u1;
                    }
                }

                bed_type_cb->Clear();
                for (size_t i = 0; i < target_values->size() && i < target_labels->size(); ++i) {
                    opt.enum_values.push_back((*target_values)[i]);
                    opt.enum_labels.push_back((*target_labels)[i]);
                    bed_type_cb->Append(_((*target_labels)[i]));
                }

                int curr_bed_type = m_config->opt_enum<BedType>("curr_bed_type");
                std::string curr_key;
                for (const auto& kv : *bed_type_def->enum_keys_map) {
                    if (kv.second == curr_bed_type) {
                        curr_key = kv.first;
                        break;
                    }
                }
                auto it = std::find(opt.enum_values.begin(), opt.enum_values.end(), curr_key);
                bed_type_cb->SetSelection(it == opt.enum_values.end() ? 0 : int(it - opt.enum_values.begin()));
            }
        }
    }

    // Per-nozzle process P1.
    disable_fields_of_nozzle_process();
    // Per-nozzle process P8: Plate / tool field states.
    apply_tool_field_states();
    // "Use Bambu defaults": shown on a Bambu printer with the tower on. Its callers refresh the row visibility afterwards
    // (Page::update_visibility), as for ConfigManipulation's toggle_line.
    tower_defaults_update_row();
}

void TabPrint::on_object_configs_changed()
{
    if (m_active_page && m_type == Preset::TYPE_PRINT)
        m_config_manipulation.toggle_consistent_layer_time_infill(m_config);
}

void TabPrint::update()
{
    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptSLA)
        return; // ys_FIXME

    m_update_cnt++;

    // ysFIXME: It's temporary workaround and should be clewer reworked:
    // Note: This workaround works till "enable_support" and "overhangs" is exclusive sets of mutually no-exclusive parameters.
    // But it should be corrected when we will have more such sets.
    // Disable check of the compatibility of the "enable_support" and "overhangs" options for saved user profile
    // NOTE: Initialization of the support_material_overhangs_queried value have to be processed just ones
    if (!m_config_manipulation.is_initialized_support_material_overhangs_queried())
    {
        const Preset& selected_preset = m_preset_bundle->prints.get_selected_preset();
        bool is_user_and_saved_preset = !selected_preset.is_system && !selected_preset.is_dirty;
        bool support_material_overhangs_queried = m_config->opt_bool("enable_support") && !m_config->opt_bool("detect_overhang_wall");
        m_config_manipulation.initialize_support_material_overhangs_queried(is_user_and_saved_preset && support_material_overhangs_queried);
    }

    // Ultra: values the saved process preset itself stores are never "corrected" (see ConfigManipulation).
    m_config_manipulation.set_reference_config(m_type == Preset::TYPE_PRINT ? &m_presets->get_selected_preset().config : nullptr);
    m_config_manipulation.update_print_fff_config(m_config, m_type < Preset::TYPE_COUNT, m_type == Preset::TYPE_PLATE);
    m_config_manipulation.set_reference_config(nullptr);

    update_description_lines();
    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();

    m_update_cnt--;

    if (m_update_cnt==0) {
        if (m_active_page && !(m_active_page->title() == "Dependencies"))
            toggle_options();
        // update() could be called during undo/redo execution
        // Update of objectList can cause a crash in this case (because m_objects doesn't match ObjectList)
        if (m_type != Preset::TYPE_MODEL && !wxGetApp().plater()->inside_snapshot_capture())
            wxGetApp().obj_list()->update_and_show_object_settings_item();

        // For object-scope tabs (TYPE_MODEL: object / part / layer-range),
        // m_config is an aggregated "global + object overrides" view (see
        // TabPrintModel::update_model_config). Forwarding it through
        // on_config_changed would write object-level values (e.g. one
        // object's support_filament) into the Plater working config, where
        // every consumer that expects global values gets polluted - most
        // visibly the per-plate pre-slice gates, which then block unrelated
        // plates. Forward the global print tab's config instead: a pure
        // object edit yields an empty diff (nothing is written), while the
        // change-notification tail of Plater::on_config_change
        // (background-process scheduling, dirty title, filament usage
        // notification) still runs, so object edits keep invalidating the
        // slice via ModelConfig::touch().
        if (m_type == Preset::TYPE_MODEL) {
            Tab* global_print_tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
            if (global_print_tab != nullptr)
                wxGetApp().mainframe->on_config_changed(global_print_tab->get_config());
        }
        else {
            wxGetApp().mainframe->on_config_changed(m_config);
        }
    }
}

void TabPrint::clear_pages()
{
    Tab::clear_pages();

    m_recommended_thin_wall_thickness_description_line = nullptr;
    m_top_bottom_shell_thickness_explanation = nullptr;
    m_fine_detail_note = nullptr;

    // Ultra (support sets): the page owns these windows, so drop the pointers with it. The three
    // icon buttons registered themselves in Tab::m_scaled_buttons for the DPI / dark-mode passes,
    // and those iterate raw pointers, so they have to come back out before the page is destroyed.
    for (ScalableButton* btn : { m_support_set_edit, m_support_set_save, m_support_set_delete })
        if (btn != nullptr)
            m_scaled_buttons.erase(std::remove(m_scaled_buttons.begin(), m_scaled_buttons.end(), btn),
                                   m_scaled_buttons.end());
    m_support_set_combo  = nullptr;
    m_support_set_apply  = nullptr;
    m_support_set_edit   = nullptr;
    m_support_set_save   = nullptr;
    m_support_set_delete = nullptr;
    m_support_set_groups = nullptr;
    m_support_set_note   = nullptr;
    m_support_set_names.clear();
    m_support_set_page_was_active = false;
    // "Use Bambu defaults": the page owns the button.
    m_tower_defaults_btn.Release();
}


//BBS: GUI refactor

static std::vector<std::string> intersect(std::vector<std::string> const& l, std::vector<std::string> const& r)
{
    std::vector<std::string> t;
    std::copy_if(r.begin(), r.end(), std::back_inserter(t), [&l](auto & e) { return std::find(l.begin(), l.end(), e) != l.end(); });
    return t;
}

static std::vector<std::string> concat(std::vector<std::string> const& l, std::vector<std::string> const& r)
{
    // std::set_union requires both inputs sorted; the callers pass unsorted option lists (UB otherwise).
    std::vector<std::string> t;
    std::vector<std::string> l_sorted = l;
    std::vector<std::string> r_sorted = r;
    std::sort(l_sorted.begin(), l_sorted.end());
    std::sort(r_sorted.begin(), r_sorted.end());
    std::set_union(l_sorted.begin(), l_sorted.end(), r_sorted.begin(), r_sorted.end(), std::back_inserter(t));
    return t;
}

static std::vector<std::string> substruct(std::vector<std::string> const& l, std::vector<std::string> const& r)
{
    std::vector<std::string> t;
    std::copy_if(l.begin(), l.end(), std::back_inserter(t), [&r](auto & e) { return std::find(r.begin(), r.end(), e) == r.end(); });
    return t;
}

// `object_config`: the parent object's config when `config` is a part's. A part's filament fills only the
// feature filaments its object leaves unset (keep_object_feature_filaments(), PrintObject.cpp); the others
// show the object's choice, which the part tab inherits from the object tab.
static DynamicPrintConfig resolved_model_config_for_tab(const DynamicPrintConfig& config, const DynamicPrintConfig* object_config = nullptr)
{
    DynamicPrintConfig resolved(config);

    if (const auto* extruder_opt = config.option<ConfigOptionInt>("extruder"); extruder_opt != nullptr && extruder_opt->value > 0) {
        const int extruder = extruder_opt->value;
        // 1-based keys: 0 there is "default", not a choice of the object.
        auto object_sets = [object_config](const char* key, bool one_based) {
            const auto* opt = object_config != nullptr ? object_config->option<ConfigOptionInt>(key) : nullptr;
            return opt != nullptr && (!one_based || opt->value > 0);
        };
        auto fill = [&resolved, &object_sets](const char* key, int value, bool one_based) {
            if (!resolved.has(key) && !object_sets(key, one_based))
                resolved.set_key_value(key, new ConfigOptionInt(value));
        };
        fill("wall_filament", extruder, true);
        fill("outer_wall_filament", 0, false);
        fill("sparse_infill_filament", extruder, true);
        fill("solid_infill_filament", extruder, true);
        // EdgeSlicer surface filaments: the object's filament resets them to "Same as walls"
        // (apply_to_print_region_config(), PrintObject.cpp).
        fill("top_surface_filament", 0, false);
        fill("bottom_surface_filament", 0, false);
        fill("ironing_filament", 0, false);
    }

    if (!resolved.has("solid_infill_filament") && resolved.has("sparse_infill_filament"))
        resolved.set_key_value("solid_infill_filament", new ConfigOptionInt(resolved.opt_int("sparse_infill_filament")));

    return resolved;
}

static void sync_plate_bed_type_to_global(DynamicPrintConfig& config)
{
    if (wxGetApp().preset_bundle == nullptr)
        return;

    DynamicConfig& global_cfg = wxGetApp().preset_bundle->project_config;
    if (global_cfg.has("curr_bed_type")) {
        BedType global_bed_type = global_cfg.opt_enum<BedType>("curr_bed_type");
        config.set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(global_bed_type));
    }
}

TabPrintModel::TabPrintModel(ParamsPanel* parent, std::vector<std::string> const & keys)
    : TabPrint(parent, Preset::TYPE_MODEL)
    , m_keys(intersect(Preset::print_options(), keys))
    , m_prints(Preset::TYPE_MODEL, Preset::print_options(), static_cast<const PrintRegionConfig&>(FullPrintConfig::defaults()))
{
    m_opt_status_value = osInitValue | osSystemValue;
    m_is_default_preset = true;
}

void TabPrintModel::build()
{
    m_presets = &m_prints;
    TabPrint::build();
    init_options_list();

    auto page = add_options_page(L("Frequent"), "empty");
        auto optgroup = page->new_optgroup("");
            optgroup->append_single_option_line("layer_height", "quality_settings_layer_height");
            optgroup->append_single_option_line("sparse_infill_density", "strength_settings_infill#sparse-infill-density");
            optgroup->append_single_option_line("wall_loops", "strength_settings_walls");
            optgroup->append_single_option_line("enable_support", "support_settings_support");
    m_pages.pop_back();
    m_pages.insert(m_pages.begin(), page);

    for (auto p : m_pages) {
        for (auto g : p->m_optgroups) {
            auto & lines = const_cast<std::vector<Line>&>(g->get_lines());
            for (auto & l : lines) {
                l.view_key = line_view_key(l);
                auto & opts = const_cast<std::vector<Option>&>(l.get_options());
                opts.erase(std::remove_if(opts.begin(), opts.end(), [this](auto & o) {
                    return !has_key(o.opt.opt_key);
                }), opts.end());
                l.undo_to_sys = true;
            }
            lines.erase(std::remove_if(lines.begin(), lines.end(), [](auto & l) {
                return l.get_options().empty();
            }), lines.end());
            // TODO: remove items from g->m_options;
            g->have_sys_config = [this] { m_back_to_sys = true; return true; };
        }
        p->m_optgroups.erase(std::remove_if(p->m_optgroups.begin(), p->m_optgroups.end(), [](auto & g) {
            return g->get_lines().empty();
        }), p->m_optgroups.end());
    }
    m_pages.erase(std::remove_if(m_pages.begin(), m_pages.end(), [&page](auto & p) {
        return p->m_optgroups.empty() && p != page;
    }), m_pages.end());

    m_default_frequent = page->m_optgroups;
    m_frequent_rows    = frequent_page_rows(nullptr, true);
    update_frequent_page();
}

void TabPrintModel::set_model_config(std::map<ObjectBase *, ModelConfig *> const & object_configs)
{
    m_object_configs = object_configs;
    // Another selection: its own overrides (update_changed_ui adds them back).
    m_view_exceptions.clear();
    m_view_unsaved.clear();
    m_prints.get_selected_preset().config.apply(*m_parent_tab->m_config);
    update_model_config();
}

void TabPrintModel::update_model_config()
{
    if (m_config_manipulation.is_applying()) {
        return;
    }
    m_config->apply(*m_parent_tab->m_config);
    if (m_type != Preset::TYPE_PLATE) {
        m_config->apply_only(*wxGetApp().plate_tab->get_config(), plate_keys);
    } else {
        sync_plate_bed_type_to_global(m_prints.get_selected_preset().config);
        sync_plate_bed_type_to_global(*m_config);
    }
    m_null_keys.clear();
    if (!m_object_configs.empty()) {
        DynamicPrintConfig const & global_config= *m_config;
        const DynamicPrintConfig local_config = resolved_model_config_for_tab(m_object_configs.begin()->second->get(), this->parent_object_config(m_object_configs.begin()->first));
        DynamicPrintConfig diff_config;
        std::vector<std::string> all_keys = local_config.keys(); // at least one has these keys
        std::vector<std::string> local_keys = intersect(m_keys, all_keys); // all equal on these keys
        if (m_object_configs.size() > 1) {
            std::vector<std::string> global_keys = m_keys; // all equal with global on these keys
            for (auto & config : m_object_configs) {
                const DynamicPrintConfig resolved_config = resolved_model_config_for_tab(config.second->get(), this->parent_object_config(config.first));
                auto equals = global_config.equal(resolved_config);
                global_keys = intersect(global_keys, equals);
                diff_config.apply_only(resolved_config, substruct(resolved_config.keys(), equals));
                all_keys = concat(all_keys, resolved_config.keys());
                local_keys = intersect(local_keys, local_config.equal(resolved_config));
            }
            all_keys = intersect(all_keys, m_keys);
            m_null_keys = substruct(substruct(all_keys, global_keys), local_keys);
            m_config->apply(diff_config);
        }
        m_all_keys = intersect(all_keys, m_keys);
        // except those than all equal on
        m_config->apply_only(local_config, local_keys);
        m_config_manipulation.apply_null_fff_config(m_config, m_null_keys, m_object_configs);

        if (m_type == Preset::Type::TYPE_PLATE) {
            // Reset m_config manually because there's no corresponding config in m_parent_tab->m_config
            for (auto plate_item : m_object_configs) {
                const DynamicPrintConfig& plate_config = plate_item.second->get();
                BedType plate_bed_type = (BedType)0;
                PrintSequence plate_print_seq = (PrintSequence)0;
                if (!plate_config.has("curr_bed_type")) {
                    // same as global
                    DynamicConfig& global_cfg = wxGetApp().preset_bundle->project_config;
                    if (global_cfg.has("curr_bed_type")) {
                        BedType global_bed_type = global_cfg.opt_enum<BedType>("curr_bed_type");
                        m_config->set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(global_bed_type));
                    }
                }
                if (!plate_config.has("first_layer_print_sequence")) {
                    m_config->set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsAuto));
                }
                else {
                    replace(m_all_keys.begin(), m_all_keys.end(), std::string("first_layer_print_sequence"), std::string("first_layer_sequence_choice"));
                    m_config->set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCustomize));
                }
                if (!plate_config.has("other_layers_print_sequence")) {
                    m_config->set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsAuto));
                }
                else {
                    replace(m_all_keys.begin(), m_all_keys.end(), std::string("other_layers_print_sequence"), std::string("other_layers_sequence_choice"));
                    m_config->set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCustomize));
                }
                notify_changed(plate_item.first);
            }
        }

    }
    toggle_options();
    if (m_active_page)
        m_active_page->update_visibility(view_filter(), true); // for taggle line
    update_dirty();
    TabPrint::reload_config();
    //update();
    if (!m_null_keys.empty()) {
        if (m_active_page) {
            for (auto k : m_null_keys) {
                auto f = m_active_page->get_field(k);
                if (f)
                    f->set_value(boost::any(), false);
            }
        }
    }
}

void TabPrintModel::reset_model_config()
{
    if (m_object_configs.empty()) return;
    wxGetApp().plater()->take_snapshot(std::string("Reset Options"));
    for (auto config : m_object_configs) {
        auto rmkeys = intersect(m_keys, config.second->keys());
        for (auto& k : rmkeys) {
            config.second->erase(k);
        }
        notify_changed(config.first);
    }
    update_model_config();
    // m_config is the aggregated "global + object overrides" view; for the
    // object-scope tabs forwarding it would push object-level values into
    // the Plater working config (see TabPrint::update). Forward the global
    // print tab's config so only global values propagate. The plate tab
    // (TYPE_PLATE) keeps forwarding its own aggregated config: its overrides
    // (bed type, print sequence) are plate-scope state that the plater
    // consumes intentionally. TabPrintPlate::reset_model_config overrides
    // this method and already forwards m_config.
    if (m_type == Preset::TYPE_MODEL) {
        Tab* global_print_tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
        if (global_print_tab != nullptr)
            wxGetApp().mainframe->on_config_changed(global_print_tab->get_config());
    }
    else {
        wxGetApp().mainframe->on_config_changed(m_config);
    }
}

bool TabPrintModel::has_key(std::string const& key)
{
    return std::find(m_keys.begin(), m_keys.end(), key) != m_keys.end();
}

void TabPrintModel::activate_selected_page(std::function<void()> throw_if_canceled)
{
    TabPrint::activate_selected_page(throw_if_canceled);
    if (m_active_page) {
        for (auto k : m_null_keys) {
            auto f = m_active_page->get_field(k);
            if (f)
                f->set_value(boost::any(), false);
        }
    }
}

void TabPrintModel::on_value_change(const std::string& opt_key, const boost::any& value)
{
    // TODO: support opt_index, translate by OptionsGroup's m_opt_map
    auto k = opt_key;
    if (m_config_manipulation.is_applying()) {
        TabPrint::on_value_change(opt_key, value);
        return;
    }
    if (!has_key(k))
        return;
    if (!m_object_configs.empty())
        wxGetApp().plater()->take_snapshot((boost::format("Change Option %s") % k).str());
    auto inull = std::find(m_null_keys.begin(), m_null_keys.end(), k);
    // always add object config
    bool set   = true; // *m_config->option(k) != *m_prints.get_selected_preset().config.option(k) || inull != m_null_keys.end();
    if (m_back_to_sys) {
        // Snapmaker #1173: resetting the shown flow type must keep the object's override while another flow
        // type of the option still differs from the process.
        const bool keep_override = m_flow_variant_view && m_flow_variant_view->is_option(k) &&
            flow_variant_slots_differ(m_config->option(k, false), m_prints.get_selected_preset().config.option(k),
                                      m_flow_variant_view->modes.size());
        if (keep_override) {
            for (auto config : m_object_configs)
                config.second->apply_only(*m_config, {k});
            m_all_keys = concat(m_all_keys, {k});
        } else {
            for (auto config : m_object_configs)
                config.second->erase(k);
            m_all_keys.erase(std::remove(m_all_keys.begin(), m_all_keys.end(), k), m_all_keys.end());
            // The arrow put back the shown slot only; the edit had written every one (below).
            if (is_process_flow_variant_option(k))
                m_config->apply_only(m_prints.get_selected_preset().config, {k});
        }
    } else if (set) {
        // The field wrote slot 0 (Standard). There is no flow type to choose here, so the typed value is the
        // object's on a High Flow nozzle as well.
        fill_process_flow_slots(*m_config, k);
        for (auto config : m_object_configs)
            config.second->apply_only(*m_config, {k});
        m_all_keys = concat(m_all_keys, {k});
    }
    if (inull != m_null_keys.end())
        m_null_keys.erase(inull);
    if (m_back_to_sys || set) update_changed_ui();
    m_back_to_sys = false;
    TabPrint::on_value_change(k, value);
    for (auto config : m_object_configs) {
        config.second->touch();
        notify_changed(config.first);
    }
    wxGetApp().params_panel()->notify_object_config_changed();

    wxGetApp().plater()->notify_filament_usage_changed();
}

void TabPrintModel::reload_config()
{
    TabPrint::reload_config();
    auto keys = m_config_manipulation.applying_keys();
    bool super_changed = false;
    for (auto & k : keys) {
        if (has_key(k)) {
            auto inull = std::find(m_null_keys.begin(), m_null_keys.end(), k);
            bool set   = *m_config->option(k) != *m_prints.get_selected_preset().config.option(k) || inull != m_null_keys.end();
            if (set) {
                for (auto config : m_object_configs)
                    config.second->apply_only(*m_config, {k});
                m_all_keys = concat(m_all_keys, {k});
            }
            if (inull != m_null_keys.end()) m_null_keys.erase(inull);
        } else {
            m_parent_tab->m_config->apply_only(*m_config, {k});
            super_changed = true;
        }
    }
    if (super_changed) {
        m_parent_tab->update_dirty();
        m_parent_tab->reload_config();
        m_parent_tab->update();
    }
}

void TabPrintModel::update_custom_dirty()
{
    for (auto k : m_null_keys) m_options_list[k] = 0;
    for (auto k : m_all_keys) m_options_list[k] &= ~osSystemValue;
}

void TabPrintModel::add_view_exceptions(std::set<std::string>& keys)
{
    // What the object / part / layer range overrides is always shown on it (design 3.5), and so is what
    // the process preset changed (the object shows those values too).
    for (const std::string& k : m_all_keys)
        keys.insert(SettingsViewKeys::base_key(k));
    for (const std::string& k : m_null_keys)
        keys.insert(SettingsViewKeys::base_key(k));
    if (m_parent_tab != nullptr)
        keys.insert(m_parent_tab->view_exceptions().begin(), m_parent_tab->view_exceptions().end());
}

//BBS: GUI refactor
TabPrintPlate::TabPrintPlate(ParamsPanel* parent) :
    TabPrintModel(parent, plate_keys)
{
    m_parent_tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
    m_type = Preset::TYPE_PLATE;
    m_keys = concat(m_keys, plate_keys);
}

void TabPrintPlate::build()
{
    m_presets = &m_prints;
    load_initial_data();

    m_config->option("curr_bed_type", true);
    m_prints.get_selected_preset().config.option("curr_bed_type", true);
    sync_plate_bed_type_to_global(m_prints.get_selected_preset().config);
    sync_plate_bed_type_to_global(*m_config);
    m_config->option("first_layer_sequence_choice", true);
    m_config->option("first_layer_print_sequence", true);
    m_config->option("other_layers_print_sequence", true);
    m_config->option("other_layers_sequence_choice", true);

    auto page = add_options_page(L("Plate Settings"), "empty");
    auto optgroup = page->new_optgroup("");
    {
        Option bed_type_option = optgroup->get_option("curr_bed_type");
        bool is_snapmaker_u1 = false;
        bool support_multi_bed_types = false;
        const Preset& printer_preset = m_preset_bundle->printers.get_edited_preset();
        auto printer_cfg = printer_preset.config;
        is_snapmaker_u1 = boost::icontains(printer_preset.name, "Snapmaker U1");
        if (auto printer_model_opt = printer_cfg.option<ConfigOptionString>("printer_model")) {
            const std::string printer_model = printer_model_opt->value;
            is_snapmaker_u1 = is_snapmaker_u1 || (boost::icontains(printer_model, "Snapmaker") && boost::icontains(printer_model, "U1"));
        }
        if (auto support_multi_bed_types_opt = printer_cfg.option<ConfigOptionBool>("support_multi_bed_types")) {
            support_multi_bed_types = support_multi_bed_types_opt->value;
        }

        if (is_snapmaker_u1) {
            if (support_multi_bed_types) {
                bed_type_option.opt.enum_values = bed_type_option.opt.enum_values_ex;
                bed_type_option.opt.enum_labels = bed_type_option.opt.enum_labels_ex;
            } else {
                bed_type_option.opt.enum_values = bed_type_option.opt.enum_values_u1;
                bed_type_option.opt.enum_labels = bed_type_option.opt.enum_labels_u1;
            }
        }
        optgroup->append_single_option_line(bed_type_option);
    }
    optgroup->append_single_option_line("skirt_start_angle");
    optgroup->append_single_option_line("print_sequence");
    optgroup->append_single_option_line("spiral_mode");
    optgroup->append_single_option_line("first_layer_sequence_choice");
    optgroup->append_single_option_line("other_layers_sequence_choice");

    for (auto& line : const_cast<std::vector<Line>&>(optgroup->get_lines())) {
        line.undo_to_sys = true;
    }
    optgroup->have_sys_config = [this] { m_back_to_sys = true; return true; };
}

void TabPrintPlate::reset_model_config()
{
    if (m_object_configs.empty()) return;
    wxGetApp().plater()->take_snapshot(std::string("Reset Options"));
    for (auto plate_item : m_object_configs) {
        auto rmkeys = intersect(m_keys, plate_item.second->keys());
        for (auto& k : rmkeys) {
            plate_item.second->erase(k);
        }
        auto plate = dynamic_cast<PartPlate*>(plate_item.first);
        plate->reset_bed_type();
        plate->reset_skirt_start_angle();
        plate->set_print_seq(PrintSequence::ByDefault);
        plate->set_first_layer_print_sequence({});
        plate->set_other_layers_print_sequence({});
        plate->set_spiral_vase_mode(false, true);
        notify_changed(plate_item.first);
    }
    update_model_config();
    wxGetApp().mainframe->on_config_changed(m_config);
}

void TabPrintPlate::on_value_change(const std::string& opt_key, const boost::any& value)
{
    auto k = opt_key;
    if (m_config_manipulation.is_applying()) {
        return;
    }
    if (!has_key(k))
        return;
    if (!m_object_configs.empty())
        wxGetApp().plater()->take_snapshot((boost::format("Change Option %s") % k).str());
    bool set = true;
    if (m_back_to_sys) {
        for (auto plate_item : m_object_configs) {
            plate_item.second->erase(k);
            auto plate = dynamic_cast<PartPlate*>(plate_item.first);
            if (k == "curr_bed_type")
                plate->reset_bed_type();
            if (k == "skirt_start_angle")
                plate->config()->erase("skirt_start_angle");
            if (k == "print_sequence")
                plate->set_print_seq(PrintSequence::ByDefault);
            if (k == "first_layer_sequence_choice")
                plate->set_first_layer_print_sequence({});
            if (k == "other_layers_sequence_choice")
                plate->set_other_layers_print_sequence({});
            if (k == "spiral_mode")
                plate->set_spiral_vase_mode(false, true);
        }
        m_all_keys.erase(std::remove(m_all_keys.begin(), m_all_keys.end(), k), m_all_keys.end());
    }
    else if (set) {
        for (auto plate_item : m_object_configs) {
            plate_item.second->apply_only(*m_config, { k });
            auto plate = dynamic_cast<PartPlate*>(plate_item.first);
            BedType bed_type;
            PrintSequence print_seq;
            LayerSeq first_layer_seq_choice;
            LayerSeq other_layer_seq_choice;
            if (k == "curr_bed_type") {
                bed_type = m_config->opt_enum<BedType>("curr_bed_type");
                plate->set_bed_type(BedType(bed_type));
            }
            if (k == "skirt_start_angle") {
                float angle = m_config->opt_float("skirt_start_angle");
                plate->config()->set_key_value("skirt_start_angle", new ConfigOptionFloat(angle));
            }
            if (k == "print_sequence") {
                print_seq = m_config->opt_enum<PrintSequence>("print_sequence");
                plate->set_print_seq(print_seq);
            }
            if (k == "first_layer_sequence_choice") {
                first_layer_seq_choice = m_config->opt_enum<LayerSeq>("first_layer_sequence_choice");
                if (first_layer_seq_choice == LayerSeq::flsAuto) {
                    plate->set_first_layer_print_sequence({});
                }
                else if (first_layer_seq_choice == LayerSeq::flsCustomize) {
                    const DynamicPrintConfig& plate_config = plate_item.second->get();
                    if (!plate_config.has("first_layer_print_sequence")) {
                        std::vector<int> initial_sequence;
                        for (int i = 0; i < wxGetApp().filaments_cnt(); i++) {
                            initial_sequence.push_back(i + 1);
                        }
                        plate->set_first_layer_print_sequence(initial_sequence);
                    }
                    wxCommandEvent evt(EVT_OPEN_PLATESETTINGSDIALOG);
                    evt.SetInt(plate->get_index());
                    evt.SetString("only_layer_sequence");
                    evt.SetEventObject(wxGetApp().plater());
                    wxPostEvent(wxGetApp().plater(), evt);
                }
            }
            if (k == "other_layers_sequence_choice") {
                other_layer_seq_choice = m_config->opt_enum<LayerSeq>("other_layers_sequence_choice");
                if (other_layer_seq_choice == LayerSeq::flsAuto) {
                    plate->set_other_layers_print_sequence({});
                }
                else if (other_layer_seq_choice == LayerSeq::flsCustomize) {
                    const DynamicPrintConfig& plate_config = plate_item.second->get();
                    if (!plate_config.has("other_layers_print_sequence")) {
                        std::vector<int> initial_sequence;
                        for (int i = 0; i < wxGetApp().filaments_cnt(); i++) {
                            initial_sequence.push_back(i + 1);
                        }
                        std::vector<LayerPrintSequence> initial_layer_sequence{ std::make_pair(std::make_pair(2, INT_MAX), initial_sequence) };
                        plate->set_other_layers_print_sequence(initial_layer_sequence);
                    }
                    wxCommandEvent evt(EVT_OPEN_PLATESETTINGSDIALOG);
                    evt.SetInt(plate->get_index());
                    evt.SetString("only_layer_sequence");
                    evt.SetEventObject(wxGetApp().plater());
                    wxPostEvent(wxGetApp().plater(), evt);
                }
            }
            if (k == "spiral_mode") {
                plate->set_spiral_vase_mode(m_config->opt_bool("spiral_mode"), false);
            }
        }
        m_all_keys = concat(m_all_keys, { k });
    }
    if (m_back_to_sys || set) update_changed_ui();
    m_back_to_sys = false;
    for (auto plate_item : m_object_configs) {
        plate_item.second->touch();
        notify_changed(plate_item.first);
    }

    wxGetApp().params_panel()->notify_object_config_changed();
    if (k == "curr_bed_type")
        validate_filament_hot_bed_nozzle_relation(parent());
    if (k == "print_sequence")
        wxGetApp().plater()->sync_print_seq_warning_notification();
    update();
}

void TabPrintPlate::notify_changed(ObjectBase* object)
{
    auto plate = dynamic_cast<PartPlate*>(object);
    auto objects_list = wxGetApp().obj_list();
    wxDataViewItemArray items;
    objects_list->GetSelections(items);
    for (auto item : items) {
        if (objects_list->GetModel()->GetItemType(item) == itPlate) {
            ObjectDataViewModelNode* node = static_cast<ObjectDataViewModelNode*>(item.GetID());
            if (node)
                node->set_action_icon(!m_all_keys.empty());
        }
    }
}

void TabPrintPlate::update_custom_dirty()
{
    for (auto k : m_null_keys)
        m_options_list[k] = 0;
    for (auto k : m_all_keys) {
        if (k == "first_layer_sequence_choice" || k == "other_layers_sequence_choice") {
            if (m_config->opt_enum<LayerSeq>("first_layer_sequence_choice") != LayerSeq::flsAuto) {
                m_options_list[k] &= ~osInitValue;
            }
            if (m_config->opt_enum<LayerSeq>("other_layers_sequence_choice") != LayerSeq::flsAuto) {
                m_options_list[k] &= ~osInitValue;
            }
        }
        if (k == "curr_bed_type") {
            DynamicConfig& global_cfg = wxGetApp().preset_bundle->project_config;
            if (global_cfg.has("curr_bed_type")) {
                BedType global_bed_type = global_cfg.opt_enum<BedType>("curr_bed_type");
                if (m_config->opt_enum<BedType>("curr_bed_type") != global_bed_type) {
                    m_options_list[k] &= ~osInitValue;
                }
            }
        }
        m_options_list[k] &= ~osSystemValue;
    }
}

TabPrintObject::TabPrintObject(ParamsPanel* parent) :
    TabPrintModel(parent, concat(PrintObjectConfig().keys(), PrintRegionConfig().keys()))
{
    m_parent_tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
}

void TabPrintObject::notify_changed(ObjectBase * object)
{
    auto obj = dynamic_cast<ModelObject*>(object);
    wxGetApp().obj_list()->object_config_options_changed({obj, nullptr});
}

//BBS: GUI refactor

TabPrintPart::TabPrintPart(ParamsPanel* parent) :
    // Ultra (support groups): a part also carries the curated part-level support keys, so the
    // part parameter panel has to render them. Everything else in the "Support" category stays
    // object-only, and TabPrintLayer is deliberately NOT widened - support settings on a height
    // range are out of scope.
    // docs/superpowers/plans/2026-09-02-support-sets-and-groups.md 2.3, 3.5.
    TabPrintModel(parent, concat(PrintRegionConfig().keys(), SettingsFactory::part_support_keys()))
{
    m_parent_tab = wxGetApp().get_model_tab();
}

// A part entry is always a ModelVolume (ObjectSettings::update_settings_list). Its object's feature filaments
// win over the part's own filament (keep_object_feature_filaments(), PrintObject.cpp).
const DynamicPrintConfig* TabPrintPart::parent_object_config(ObjectBase* entry) const
{
    const auto* volume = dynamic_cast<const ModelVolume*>(entry);
    return volume != nullptr && volume->get_object() != nullptr ? &volume->get_object()->config.get() : nullptr;
}

void TabPrintPart::notify_changed(ObjectBase * object)
{
    auto vol = dynamic_cast<ModelVolume*>(object);
    wxGetApp().obj_list()->object_config_options_changed({vol->get_object(), vol});
}

static std::string layer_height = "layer_height";
TabPrintLayer::TabPrintLayer(ParamsPanel* parent) :
    TabPrintModel(parent, concat({ layer_height }, PrintRegionConfig().keys()))
{
    m_parent_tab = wxGetApp().get_model_tab();
}

void TabPrintLayer::notify_changed(ObjectBase * object)
{
    for (auto config : m_object_configs) {
        if (!config.second->has(layer_height)) {
            auto option = m_parent_tab->get_config()->option(layer_height);
            config.second->set_key_value(layer_height, option->clone());
        }
        auto objects_list = wxGetApp().obj_list();
        wxDataViewItemArray items;
        objects_list->GetSelections(items);
        for (auto item : items)
            objects_list->add_settings_item(item, &config.second->get());
    }
}

void TabPrintLayer::update_custom_dirty()
{
    for (auto k : m_null_keys) m_options_list[k] = 0;
    for (auto k : m_all_keys) m_options_list[k] &= ~osSystemValue;

    auto option = m_parent_tab->get_config()->option(layer_height);
    for (auto config : m_object_configs) {
        if (!config.second->has(layer_height)) {
            config.second->set_key_value(layer_height, option->clone());
            m_options_list[layer_height] = osInitValue | osSystemValue;
        }
        else if (config.second->opt_float(layer_height) == option->getFloat())
            m_options_list[layer_height] = osInitValue | osSystemValue;
    }
}

bool Tab::validate_custom_gcode(const wxString& title, const std::string& gcode)
{
    std::vector<std::string> tags;
    bool invalid = GCodeProcessor::contains_reserved_tags(gcode, 5, tags, wxGetApp().preset_bundle->is_bbl_vendor());
    if (invalid) {
        std::string lines = ":\n";
        for (const std::string& keyword : tags)
            lines += ";" + keyword + "\n";
        wxString reports = format_wxstr(
            _L_PLURAL("Following line %s contains reserved keywords.\nPlease remove it, or will beat G-code visualization and printing time estimation.",
                      "Following lines %s contain reserved keywords.\nPlease remove them, or will beat G-code visualization and printing time estimation.",
                      tags.size()),
            lines);
        //wxMessageDialog dialog(wxGetApp().mainframe, reports, _L("Found reserved keywords in") + " " + _(title), wxICON_WARNING | wxOK);
        MessageDialog dialog(wxGetApp().mainframe, reports, _L("Reserved keywords found") + " " + _(title), wxICON_WARNING | wxOK);
        dialog.ShowModal();
    }
    return !invalid;
}

static void validate_custom_gcode_cb(Tab* tab, const wxString& title, const t_config_option_key& opt_key, const boost::any& value) {
    tab->validate_custom_gcodes_was_shown = !Tab::validate_custom_gcode(title, boost::any_cast<std::string>(value));
    tab->update_dirty();
    tab->on_value_change(opt_key, value);
}

static void validate_custom_gcode_cb(Tab* tab, ConfigOptionsGroupShp opt_group, const t_config_option_key& opt_key, const boost::any& value) {
    tab->validate_custom_gcodes_was_shown = !Tab::validate_custom_gcode(opt_group->title, boost::any_cast<std::string>(value));
    tab->update_dirty();
    tab->on_value_change(opt_key, value);
}

// Orca: names the field the way its page does. The option label alone is ambiguous, as the machine's
// and the filament's custom G-code are both labelled "Start G-code".
static wxString custom_gcode_group_title(const Page* page, const t_config_option_key& opt_key)
{
    if (page)
        for (const auto& opt_group : page->m_optgroups)
            for (const auto& opt : opt_group->opt_map())
                if (opt.second.first == opt_key)
                    return opt_group->title;
    return from_u8(opt_key);
}

void Tab::edit_custom_gcode(const t_config_option_key& opt_key)
{
    EditGCodeDialog dlg = EditGCodeDialog(this, opt_key, get_custom_gcode(opt_key));
    if (dlg.ShowModal() == wxID_OK) {
        const std::string edited_gcode = dlg.get_edited_gcode();
        // Orca: this dialog writes the value straight into the config, bypassing the field's change
        // handler, so the reserved keyword check has to run here as it does when editing in place.
        validate_custom_gcodes_was_shown = !validate_custom_gcode(custom_gcode_group_title(m_active_page, opt_key), edited_gcode);
        set_custom_gcode(opt_key, edited_gcode);
        update_dirty();
        update();
    }
}

const std::string& Tab::get_custom_gcode(const t_config_option_key& opt_key)
{
    return m_config->opt_string(opt_key);
}

void Tab::set_custom_gcode(const t_config_option_key& opt_key, const std::string& value)
{
    DynamicPrintConfig new_conf = *m_config;
    new_conf.set_key_value(opt_key, new ConfigOptionString(value));
    load_config(new_conf);
}

const std::string& TabFilament::get_custom_gcode(const t_config_option_key& opt_key)
{
    return m_config->opt_string(opt_key, unsigned(0));
}

void TabFilament::set_custom_gcode(const t_config_option_key& opt_key, const std::string& value)
{
    std::vector<std::string> gcodes = static_cast<const ConfigOptionStrings*>(m_config->option(opt_key))->values;
    gcodes[0] = value;

    DynamicPrintConfig new_conf = *m_config;
    new_conf.set_key_value(opt_key, new ConfigOptionStrings(gcodes));
    load_config(new_conf);
}

PageShp TabFilament::add_filament_overrides_page()
{
    //BBS
    PageShp page = add_options_page(L("Setting Overrides"), "custom-gcode_setting_override"); // ORCA: icon only visible on placeholders
    ConfigOptionsGroupShp optgroup = page->new_optgroup(L("Retraction"), L"param_retraction");

    auto append_single_option_line = [optgroup, this](const std::string& opt_key)
    {
        Line line {"",""};
        //BBS
        line = optgroup->create_single_option_line(optgroup->get_option(opt_key));

        line.near_label_widget = [this, optgroup_wk = ConfigOptionsGroupWkp(optgroup), opt_key](wxWindow* parent) {
            auto check_box = new ::CheckBox(parent); // ORCA modernize checkboxes
            check_box->SetName("override " + opt_key); // what the automation lists it as
            check_box->Bind(wxEVT_TOGGLEBUTTON, [this, optgroup_wk, opt_key](wxCommandEvent& evt) {
                const bool is_checked = evt.IsChecked();
                const int option_index = is_filament_flow_variant_option(opt_key)
                    ? int(flow_variant_view_index())
                    : 0;
                if (auto optgroup_sh = optgroup_wk.lock(); optgroup_sh) {
                    if (Field *field = optgroup_sh->get_fieldc(opt_key, option_index); field != nullptr) {
                        field->toggle(is_checked);

                        if (is_checked) {
                            // A High-Flow (or other non-first) slot with no value of its own starts
                            // from the Standard override, or the printer value when that is unset
                            // too - never from whatever the field held (nan for a nil default).
                            const ConfigOption *opt = m_config->option(opt_key);
                            const auto *vec = dynamic_cast<const ConfigOptionVectorBase *>(opt);
                            if (option_index > 0 && vec != nullptr && vec->is_nil(size_t(option_index))) {
                                const int slot = filament_override_effective_slot(opt, size_t(option_index));
                                const boost::any seed = slot == 0 ?
                                    optgroup_sh->get_config_value(*m_config, opt_key, 0) :
                                    optgroup_sh->get_config_value(m_preset_bundle->printers.get_edited_preset().config,
                                                                  opt_key.substr(strlen("filament_")), 0);
                                field->set_value(seed, false);
                            }
                            field->update_na_value(_(L("N/A")));
                            field->set_last_meaningful_value();
                        }
                        else {
                            const std::string printer_opt_key = opt_key.substr(strlen("filament_"));
                            const auto printer_config = m_preset_bundle->printers.get_edited_preset().config;
                            const boost::any printer_config_value = optgroup_sh->get_config_value(printer_config, printer_opt_key, 0);
                            field->update_na_value(printer_config_value);
                            const ConfigOptionDef *option_def = m_config->def()->get(opt_key);
                            if (option_def != nullptr &&
                                (option_def->type == coFloats || option_def->type == coPercents)) {
                                const double nil_value = ConfigOptionFloatsNullable::nil_value();
                                Slic3r::GUI::change_opt_value(*m_config, opt_key, nil_value, option_index);
                                field->set_value(printer_config_value, false);
                                on_value_change(opt_key, nil_value);
                                update_dirty();
                            } else {
                                field->set_na_value();
                            }
                        }
                    }
                }
                // Orca #11517: let the CheckBox widget's own handler run too, so its image follows the click.
                evt.Skip();
            }, check_box->GetId());

            m_overrides_options[opt_key] = check_box;
            return check_box;
        };

        optgroup->append_line(line);
    };

    for (const std::string opt_key : {  "filament_retraction_length",
                                        "filament_z_hop",
                                        "filament_z_hop_types",
                                        "filament_retract_lift_above",
                                        "filament_retract_lift_below",
                                        "filament_retract_lift_enforce",
                                        "filament_retraction_speed",
                                        "filament_deretraction_speed",
                                        "filament_retract_restart_extra",
                                        "filament_retraction_minimum_travel",
                                        "filament_retract_when_changing_layer",
                                        "filament_wipe",
                                        //BBS
                                        "filament_wipe_distance",
                                        "filament_retract_before_wipe",
                                        // Orca
                                        "filament_retract_after_wipe",
                                        "filament_long_retractions_when_cut",
                                        "filament_retraction_distances_when_cut",
                                        "filament_retract_length_toolchange",
                                        "filament_retract_restart_extra_toolchange"
                                        //SoftFever
                                        // "filament_seam_gap"
                                     })
        append_single_option_line(opt_key);

    // Bambu Studio 02.09.01.70 (Tab.cpp:4663-4673): Speed, the filament overhang overrides. Plain lines under one
    // switch, as in Bambu: override_process_overhang_speed shows the rest (update_filament_overrides_page).
    ConfigOptionsGroupShp speed_optgroup = page->new_optgroup(L("Speed"), L"param_speed");
    for (const char *opt_key : { "override_process_overhang_speed",
                                 "filament_enable_overhang_speed",
                                 "filament_overhang_1_4_speed",
                                 "filament_overhang_2_4_speed",
                                 "filament_overhang_3_4_speed",
                                 "filament_overhang_4_4_speed",
                                 "filament_overhang_totally_speed",
                                 "filament_bridge_speed" })
        speed_optgroup->append_single_option_line(opt_key);

    // Orca #11194: filament ironing overrides. Unlike the retraction overrides above, these
    // fall back to the PROCESS preset (ironing_flow / ironing_spacing / ironing_inset /
    // ironing_speed), not the printer preset.
    ConfigOptionsGroupShp ironing_optgroup = page->new_optgroup(L("Ironing"), L"param_ironing");
    auto append_ironing_option = [this, ironing_optgroup](const std::string& opt_key)
    {
        Line line = ironing_optgroup->create_single_option_line(ironing_optgroup->get_option(opt_key));

        line.near_label_widget = [this, optgroup_wk = ConfigOptionsGroupWkp(ironing_optgroup), opt_key](wxWindow* parent) {
            auto check_box = new ::CheckBox(parent); // ORCA modernize checkboxes
            check_box->SetName("override " + opt_key); // what the automation lists it as
            check_box->Bind(wxEVT_TOGGLEBUTTON, [this, optgroup_wk, opt_key](wxCommandEvent& evt) {
                const bool is_checked = evt.IsChecked();
                if (auto optgroup_sh = optgroup_wk.lock(); optgroup_sh) {
                    if (Field *field = optgroup_sh->get_fieldc(opt_key, 0); field != nullptr) {
                        field->toggle(is_checked);
                        const std::string process_opt_key = opt_key.substr(strlen("filament_"));
                        const auto &process_config = m_preset_bundle->prints.get_edited_preset().config;
                        const boost::any process_value = optgroup_sh->get_config_value(process_config, process_opt_key, 0);
                        if (is_checked) {
                            // Start the override from the process value the slice uses today.
                            const ConfigOption *opt = m_config->option(opt_key);
                            const auto *vec = dynamic_cast<const ConfigOptionVectorBase *>(opt);
                            if (vec != nullptr && vec->is_nil(0) && !process_value.empty())
                                field->set_value(process_value, false);
                            field->update_na_value(_(L("N/A")));
                            field->set_last_meaningful_value();
                        } else {
                            field->update_na_value(process_value);
                            const double nil_value = ConfigOptionFloatsNullable::nil_value();
                            Slic3r::GUI::change_opt_value(*m_config, opt_key, nil_value, 0);
                            field->set_value(process_value, false);
                            on_value_change(opt_key, nil_value);
                            update_dirty();
                        }
                    }
                }
                // Orca #11517: let the CheckBox widget's own handler run too, so its image follows the click.
                evt.Skip();
            }, check_box->GetId());

            m_overrides_options[opt_key] = check_box;
            return check_box;
        };

        ironing_optgroup->append_line(line);
    };

    for (const std::string opt_key : { "filament_ironing_flow",
                                       "filament_ironing_spacing",
                                       "filament_ironing_inset",
                                       "filament_ironing_speed" })
        append_ironing_option(opt_key);

    return page;
}

void TabFilament::update_filament_overrides_page(const DynamicPrintConfig* printers_config)
{
    if (!m_active_page || m_active_page->title() != "Setting Overrides")
        return;

    // Bambu Studio 02.09.01.70 (Tab.cpp:4764-4777): the overhang override rows follow its switch, the speed rows
    // also the filament's own slowdown switch. Read at the flow variant on view, as the slice reads them.
    {
        const size_t flow_index = flow_variant_view_index();
        auto bool_at = [this, flow_index](const char *opt_key, bool fallback) {
            const auto *opt = m_config->option<ConfigOptionBoolsNullable>(opt_key);
            if (opt == nullptr || opt->values.empty())
                return fallback;
            const size_t i = flow_index < opt->values.size() ? flow_index : 0;
            return opt->is_nil(i) ? fallback : opt->values[i] != 0;
        };
        const bool overhang_override = bool_at("override_process_overhang_speed", false);
        const bool overhang_slowdown = bool_at("filament_enable_overhang_speed", true);
        toggle_line("filament_enable_overhang_speed", overhang_override);
        toggle_line("filament_bridge_speed", overhang_override);
        for (const char *opt_key : { "filament_overhang_1_4_speed", "filament_overhang_2_4_speed", "filament_overhang_3_4_speed",
                                     "filament_overhang_4_4_speed", "filament_overhang_totally_speed" })
            toggle_line(opt_key, overhang_override && overhang_slowdown);
    }

    //BBS: GUI refactor
    if (m_overrides_options.size() <= 0)
        return;

    Page* page = m_active_page;

    // Orca #11194: ironing overrides. An unset override shows the process preset's value.
    const auto og_ironing_it = std::find_if(page->m_optgroups.begin(), page->m_optgroups.end(), [](const ConfigOptionsGroupShp og) { return og->title == "Ironing"; });
    if (og_ironing_it != page->m_optgroups.end()) {
        ConfigOptionsGroupShp ironing_optgroup = *og_ironing_it;
        const auto &process_config = m_preset_bundle->prints.get_edited_preset().config;
        for (const std::string opt_key : { "filament_ironing_flow",
                                           "filament_ironing_spacing",
                                           "filament_ironing_inset",
                                           "filament_ironing_speed" }) {
            auto it = m_overrides_options.find(opt_key);
            if (it == m_overrides_options.end())
                continue;
            const auto *option = dynamic_cast<const ConfigOptionVectorBase*>(m_config->option(opt_key));
            const bool is_checked = option != nullptr && !option->is_nil(0);
            it->second->Enable(true);
            it->second->SetValue(is_checked);

            Field* field = ironing_optgroup->get_fieldc(opt_key, 0);
            if (field == nullptr)
                continue;
            if (!is_checked) {
                const boost::any process_value = ironing_optgroup->get_config_value(process_config, opt_key.substr(strlen("filament_")), 0);
                field->update_na_value(process_value);
                field->set_value(process_value, false);
            }
            field->toggle(is_checked);
        }
    }

    const auto og_it = std::find_if(page->m_optgroups.begin(), page->m_optgroups.end(), [](const ConfigOptionsGroupShp og) { return og->title == "Retraction"; });
    if (og_it == page->m_optgroups.end())
        return;
    ConfigOptionsGroupShp optgroup = *og_it;

    std::vector<std::string> opt_keys = {   "filament_retraction_length",
                                            "filament_z_hop",
                                            "filament_z_hop_types",
                                            "filament_retract_lift_above",
                                            "filament_retract_lift_below",
                                            "filament_retract_lift_enforce",
                                            "filament_retraction_speed",
                                            "filament_deretraction_speed",
                                            "filament_retract_restart_extra",
                                            "filament_retraction_minimum_travel",
                                            "filament_retract_when_changing_layer",
                                            "filament_wipe",
                                            //BBS
                                            "filament_wipe_distance",
                                            "filament_retract_before_wipe",
                                            // Orca
                                            "filament_retract_after_wipe",
                                            "filament_long_retractions_when_cut",
                                            "filament_retraction_distances_when_cut",
                                            "filament_retract_length_toolchange",
                                            "filament_retract_restart_extra_toolchange"
                                            //SoftFever
                                            // "filament_seam_gap"
                                        };

    const int flow_index = int(flow_variant_view_index());
    const int extruder_idx = 0; // #ys_FIXME
    const int retract_length_index = is_filament_flow_variant_option("filament_retraction_length") ? flow_index : extruder_idx;

    const ConfigOptionVectorBase* retract_length =
        dynamic_cast<const ConfigOptionVectorBase*>(m_config->option("filament_retraction_length"));
    const bool have_retract_length = retract_length == nullptr || retract_length->is_nil(retract_length_index) ||
                                     m_config->opt_float("filament_retraction_length", retract_length_index) > 0;

    for (const std::string& opt_key : opt_keys)
    {
        const int option_index = is_filament_flow_variant_option(opt_key) ? flow_index : extruder_idx;
        // Orca #18278: the toolchange retraction overrides stay editable when ordinary retraction is 0
        // (a toolchange can still retract on its own).
        bool is_checked = have_retract_length || opt_key == "filament_retraction_length" ||
                          opt_key == "filament_retract_length_toolchange" || opt_key == "filament_retract_restart_extra_toolchange";
        m_overrides_options[opt_key]->Enable(is_checked);

        const ConfigOptionVectorBase* option = dynamic_cast<const ConfigOptionVectorBase*>(m_config->option(opt_key));
        is_checked &= option != nullptr && !option->is_nil(option_index);
        m_overrides_options[opt_key]->SetValue(is_checked);

        Field* field = optgroup->get_fieldc(opt_key, option_index);
        if (field == nullptr) continue;

        if (opt_key == "filament_long_retractions_when_cut") {
            int machine_enabled_level = printers_config->option<ConfigOptionInt>(
                "enable_long_retraction_when_cut")->value;
            bool machine_enabled = machine_enabled_level == LongRectrationLevel::EnableFilament;
            toggle_line(opt_key, machine_enabled);
            field->toggle(is_checked && machine_enabled);
        } else if (opt_key == "filament_retraction_distances_when_cut") {
            int machine_enabled_level = printers_config->option<ConfigOptionInt>(
                "enable_long_retraction_when_cut")->value;
            bool machine_enabled = machine_enabled_level == LongRectrationLevel::EnableFilament;
            bool filament_enabled = m_config->option<ConfigOptionBools>("filament_long_retractions_when_cut")->values[option_index] == 1;
            toggle_line(opt_key, filament_enabled && machine_enabled);
            field->toggle(is_checked && filament_enabled && machine_enabled);
        } else {
            if (!is_checked) {
                // What applies when this slot has no override: in a High-Flow (non-first)
                // view the Standard override if it is set, else the printer value. This is
                // also what slicing uses (compose_filament_flow_variant_segment).
                const bool from_standard = option_index > 0 &&
                    filament_override_effective_slot(m_config->option(opt_key), size_t(option_index)) == 0;
                const std::string printer_opt_key = opt_key.substr(strlen("filament_"));
                boost::any fallback_value = from_standard ?
                    optgroup->get_config_value(*m_config, opt_key, 0) :
                    optgroup->get_config_value(*printers_config, printer_opt_key, extruder_idx);
                field->update_na_value(fallback_value);
                field->set_value(fallback_value, false);
            }

            field->toggle(is_checked);
        }
    }
}

void TabFilament::build()
{
    m_presets = &m_preset_bundle->filaments;
    load_initial_data();

    auto page = add_options_page(L("Filament"), "custom-gcode_filament"); // ORCA: icon only visible on placeholders
    const PageShp filament_page = page;
        //BBS
        auto optgroup = page->new_optgroup(L("Basic information"), L"param_information");
        optgroup->append_single_option_line("filament_type"); // ORCA use same width with other elements
        optgroup->append_single_option_line("filament_vendor");
        optgroup->append_single_option_line("filament_soluble");
        // BBS
        optgroup->append_single_option_line("filament_is_support");
        // Orca #10780 (Bambu Studio Tab.cpp). Edge D10 (Type 2 material blocks): Advanced mode, so users can merge
        // or split the categories "Separate materials" bands by; same help page as that option.
        optgroup->append_single_option_line("filament_adhesiveness_category", "multimaterial_settings_prime_tower");
        // Bambu Studio 02.09.01.70 Tab.cpp:4804: read by Process > Others > Reduce infill retraction = Auto.
        optgroup->append_single_option_line("filament_metal_stickiness");
        //optgroup->append_single_option_line("filament_colour");
        optgroup->append_single_option_line("required_nozzle_HRC");
        optgroup->append_single_option_line("default_filament_colour");
        {
            // A full-width line, like the price note: OG_CustomCtrl draws a labelled line from its
            // first option, so a labelled line with only a widget crashed when the page showed.
            Line makeup_line = Line{ "", "" };
            makeup_line.full_width = 1;
            makeup_line.widget = [this](wxWindow* parent) { return makeup_create_widget(parent); };
            optgroup->append_line(makeup_line);
        }
        optgroup->append_single_option_line("filament_diameter");

        optgroup->append_single_option_line("filament_density");
        optgroup->append_single_option_line("filament_shrink");
        optgroup->append_single_option_line("filament_shrinkage_compensation_z");
        optgroup->append_single_option_line("filament_cost");
        {
            // Your own price (Filament prices window) shadows this preset's Price when set: say so here.
            Line price_note_line = Line{ "", "" };
            price_note_line.full_width = 1;
            price_note_line.widget = [this](wxWindow* parent) { return price_note_create_widget(parent); };
            optgroup->append_line(price_note_line);
        }
        optgroup->append_single_option_line("filament_z_offset");
        //BBS
        optgroup->append_single_option_line("temperature_vitrification");
        optgroup->append_single_option_line("fins_extrude_safe_temp");
        // filament_is_high_temperature is controlled by preset data, not user-facing
        optgroup->append_single_option_line("idle_temperature");
        // BBS: Bambu Studio shows its wipe-tower cooling (a Develop-mode option) in this group, next to
        // its tower settings.
        optgroup->append_single_option_line("filament_cooling_before_tower");
        optgroup->append_single_option_line("filament_tower_ironing_area");
        optgroup->append_single_option_line("filament_prime_tower_speed_factor_curve");
        Line line = { L("Recommended nozzle temperature"), L("Recommended nozzle temperature range of this filament. 0 means no set") };
        line.append_option(optgroup->get_option("nozzle_temperature_range_low"));
        line.append_option(optgroup->get_option("nozzle_temperature_range_high"));
        optgroup->append_line(line);

        optgroup->m_on_change = [this, optgroup](t_config_option_key opt_key, boost::any value) {
            DynamicPrintConfig &filament_config = wxGetApp().preset_bundle->filaments.get_edited_preset().config;

            update_dirty();
            if (!m_postpone_update_ui && (opt_key == "nozzle_temperature_range_low" || opt_key == "nozzle_temperature_range_high")) {
                m_config_manipulation.check_nozzle_recommended_temperature_range(&filament_config);
            }
            on_value_change(opt_key, value);
        };

        // Orca: New section to focus on flow rate and PA to declutter general section
        optgroup = page->new_optgroup(L("Flow ratio and Pressure Advance"), L"param_flow_ratio_and_pressure_advance");
        optgroup->append_single_option_line("pellet_flow_coefficient", "pellet-flow-coefficient");
        optgroup->append_single_option_line("filament_flow_ratio");

        optgroup->append_single_option_line("enable_pressure_advance", "pressure-advance-calib");
        optgroup->append_single_option_line("pressure_advance", "pressure-advance-calib");

        // Orca: adaptive pressure advance and calibration model
        optgroup->append_single_option_line("adaptive_pressure_advance", "adaptive-pressure-advance-calib");
        optgroup->append_single_option_line("adaptive_pressure_advance_overhangs", "adaptive-pressure-advance-calib");
        optgroup->append_single_option_line("adaptive_pressure_advance_bridges", "adaptive-pressure-advance-calib");

        Option option = optgroup->get_option("adaptive_pressure_advance_model");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = 15;
        optgroup->append_single_option_line(option);
        // Orca #14198: check the adaptive PA model when it is edited.
        optgroup->m_on_change = [this](const t_config_option_key& opt_key, const boost::any& value) {
            DynamicPrintConfig& filament_config = m_preset_bundle->filaments.get_edited_preset().config;

            update_dirty();
            if (opt_key.substr(0, opt_key.find('#')) == "adaptive_pressure_advance_model")
                m_config_manipulation.check_adaptive_pressure_advance_model(&filament_config);

            on_value_change(opt_key, value);
        };
        //

        optgroup = page->new_optgroup(L("Print chamber temperature"), L"param_chamber_temp");
        optgroup->append_single_option_line("activate_chamber_temp_control", "chamber-temperature");
        line = { L("Chamber temperature"), L("Target chamber temperature, and the minimal chamber temperature at which printing should start") };
        line.label_path = "chamber-temperature";
        Option chamber_temp_target_opt = optgroup->get_option("chamber_temperature");
        chamber_temp_target_opt.opt.label = L("Target");
        line.append_option(chamber_temp_target_opt);
        Option chamber_min_temp_opt = optgroup->get_option("chamber_minimal_temperature");
        chamber_min_temp_opt.opt.label = L("Minimal");
        line.append_option(chamber_min_temp_opt);
        optgroup->append_line(line);
        optgroup->m_on_change = [this](t_config_option_key opt_key, boost::any value) {
            DynamicPrintConfig& filament_config = m_preset_bundle->filaments.get_edited_preset().config;

            update_dirty();
            // The target against the material's safe chamber temperature. Asked of "chamber_temperatures" (Bambu
            // Studio's name for the key) in the bed temperature group's handler, it never ran.
            if (opt_key == "chamber_temperature")
                m_config_manipulation.check_chamber_temperature(&filament_config);
            if (opt_key == "chamber_minimal_temperature" || opt_key == "chamber_temperature")
                m_config_manipulation.check_chamber_minimal_temperature(&filament_config);

            on_value_change(opt_key, value);
        };

        optgroup->append_separator();


        optgroup = page->new_optgroup(L("Print temperature"), L"param_extruder_temp");
        line = { L("Nozzle"), L("Nozzle temperature when printing") };
        line.append_option(optgroup->get_option("nozzle_temperature_initial_layer"));
        line.append_option(optgroup->get_option("nozzle_temperature"));
        optgroup->append_line(line);

        optgroup = page->new_optgroup(L("Bed temperature"), L"param_bed_temp");
        // Initial label/tooltip are picked based on the printer selected at build time;
        // toggle_options() re-applies them whenever the user switches printers, so the
        // row stays in sync with the bed-type combobox (U1 = Cool Steel Plate, others =
        // Cool Plate (SuperTack)). Both names map to the same btSuperTack enumerator.
        // Cool Plate / High Temp rows use the names the bed type list uses: U1 default
        // list says "Cool Plate" and "Smooth PEI Plate"; other lists say "Smooth Cool Plate"
        // and (non-U1) "Smooth High Temp Plate".
        bool        is_u1_at_build = false;
        const auto *printer_model_opt_build = m_preset_bundle->printers.get_edited_preset().config.option<ConfigOptionString>("printer_model");
        if (printer_model_opt_build) {
            const std::string &pm = printer_model_opt_build->value;
            is_u1_at_build = boost::icontains(pm, "Snapmaker") && boost::icontains(pm, "U1");
        }
        line = { is_u1_at_build ? L("Cool Steel Plate") : L("Cool Plate (SuperTack)"),
                 L("Bed temperature when this plate is installed. A value of 0 means the filament does not support printing on this plate.") };
        line.append_option(optgroup->get_option("supertack_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("supertack_plate_temp"));
        optgroup->append_line(line);

        line = { is_u1_at_build ? L("Cool Plate") : L("Smooth Cool Plate"),
                 L("Bed temperature when this plate is installed. A value of 0 means the filament does not support printing on this plate.") };
        line.append_option(optgroup->get_option("cool_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("cool_plate_temp"));
        optgroup->append_line(line);

        line = { L("Textured Cool Plate"),
                 L("Bed temperature when this plate is installed. A value of 0 means the filament does not support printing on this plate.") };
        line.append_option(optgroup->get_option("textured_cool_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("textured_cool_plate_temp"));
        optgroup->append_line(line);

        line = { L("Engineering Plate"),
                 L("Bed temperature when this plate is installed. A value of 0 means the filament does not support printing on this plate.") };
        line.append_option(optgroup->get_option("eng_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("eng_plate_temp"));
        optgroup->append_line(line);

        line = { is_u1_at_build ? L("Smooth PEI Plate") : L("Smooth High Temp Plate"),
                 L("Bed temperature when this plate is installed. A value of 0 means the filament does not support printing on this plate.") };
        line.append_option(optgroup->get_option("hot_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("hot_plate_temp"));
        optgroup->append_line(line);

        line = { L("Textured PEI Plate"),
                 L("Bed temperature when this plate is installed. A value of 0 means the filament does not support printing on this plate.") };
        line.append_option(optgroup->get_option("textured_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("textured_plate_temp"));
        optgroup->append_line(line);

        line = {L("Graphic Effect Plate"),
                L("Bed temperature when this plate is installed. A value of 0 means the filament does not support printing on this plate.")};
        line.append_option(optgroup->get_option("graphic_effect_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("graphic_effect_plate_temp"));
        optgroup->append_line(line);

        optgroup->m_on_change = [this](t_config_option_key opt_key, boost::any value)
        {
            DynamicPrintConfig& filament_config = wxGetApp().preset_bundle->filaments.get_edited_preset().config;

            update_dirty();
            /*if (opt_key == "cool_plate_temp" || opt_key == "cool_plate_temp_initial_layer") {
                m_config_manipulation.check_bed_temperature_difference(BedType::btPC, &filament_config);
            }
            else if (opt_key == "eng_plate_temp" || opt_key == "eng_plate_temp_initial_layer") {
                m_config_manipulation.check_bed_temperature_difference(BedType::btEP, &filament_config);
            }
            else if (opt_key == "hot_plate_temp" || opt_key == "hot_plate_temp_initial_layer") {
                m_config_manipulation.check_bed_temperature_difference(BedType::btPEI, &filament_config);
            }
            else if (opt_key == "textured_plate_temp" || opt_key == "textured_plate_temp_initial_layer") {
                m_config_manipulation.check_bed_temperature_difference(BedType::btPTE, &filament_config);
            }
            else */if (opt_key == "nozzle_temperature") {
                m_config_manipulation.check_nozzle_temperature_range(&filament_config, int(flow_variant_view_index()));
            }
            else if (opt_key == "nozzle_temperature_initial_layer") {
                m_config_manipulation.check_nozzle_temperature_initial_layer_range(&filament_config, int(flow_variant_view_index()));
            }

            on_value_change(opt_key, value);
        };

        //BBS
        optgroup = page->new_optgroup(L("Volumetric speed limitation"), L"param_volumetric_speed");
        optgroup->append_single_option_line("filament_max_volumetric_speed");
        optgroup->append_single_option_line("filament_max_print_speed"); // Edge
        // Orca #12688 / Bambu Studio: cap the flow at the fit of layer height and line width as well.
        optgroup->append_single_option_line("filament_adaptive_volumetric_speed");
        optgroup->append_single_option_line("filament_adaptive_flow_table"); // Edge: shown while the box above is on

        // Per-nozzle process P4 (spec 09-07 "Phase 5"): values this filament takes on particular nozzles, e.g. a hotter
        // temperature and a higher volumetric speed on a 0.6. Resolved when the print is sliced
        // (resolve_filament_nozzle_variants), so one preset in two slots of a mixed machine prints right on both.
        // P5: no raw text box any more. Values for a nozzle size are edited in place with the Nozzle size switch above
        // the settings; this line sums up every value and opens the table (values for one tool live there).
        optgroup = page->new_optgroup(L("Values per nozzle (experimental)"), L"param_volumetric_speed");
        {
            Line nozzle_values_line = Line{ "", "" };
            nozzle_values_line.full_width = 1;
            nozzle_values_line.widget = [this](wxWindow* parent) { return nozzle_values_create_widget(parent); };
            optgroup->append_line(nozzle_values_line);
        }

        //line = { "", "" };
        //line.full_width = 1;
        //line.widget = [this](wxWindow* parent) {
        //    return description_line_widget(parent, &m_volumetric_speed_description_line);
        //};
        //optgroup->append_line(line);

    page = add_options_page(L("Cooling"), "custom-gcode_cooling_fan"); // ORCA: icon only visible on placeholders
    const PageShp cooling_page = page;

        //line = { "", "" };
        //line.full_width = 1;
        //line.widget = [this](wxWindow* parent) {
        //    return description_line_widget(parent, &m_cooling_description_line);
        //};
        //optgroup->append_line(line);
        optgroup = page->new_optgroup(L("Cooling for specific layer"), L"param_cooling_specific_layer");
        optgroup->append_single_option_line("close_fan_the_first_x_layers");
        // ORCA: explicit override for the part cooling fan on layer 0; also anchors the ramp when "Full fan speed at layer" is set.
        optgroup->append_single_option_line("initial_layer_fan_speed");
        optgroup->append_single_option_line("full_fan_speed_layer");

        optgroup = page->new_optgroup(L("Part cooling fan"), L"param_cooling_part_fan");
        line = { L("Min fan speed threshold"), L("Part cooling fan speed will start to run at min speed when the estimated layer time is no longer than the layer time in setting. When layer time is shorter than threshold, fan speed is interpolated between the minimum and maximum fan speed according to layer printing time") };
        line.label_path = "auto-cooling";
        line.append_option(optgroup->get_option("fan_min_speed"));
        line.append_option(optgroup->get_option("fan_cooling_layer_time"));
        optgroup->append_line(line);
        line = { L("Max fan speed threshold"), L("Part cooling fan speed will be max when the estimated layer time is shorter than the setting value") };
        line.label_path = "auto-cooling";
        line.append_option(optgroup->get_option("fan_max_speed"));
        line.append_option(optgroup->get_option("slow_down_layer_time"));
        optgroup->append_line(line);
        optgroup->append_single_option_line("reduce_fan_stop_start_freq");
        optgroup->append_single_option_line("slow_down_for_layer_cooling");
        optgroup->append_single_option_line("dont_slow_down_outer_wall");
        optgroup->append_single_option_line("slow_down_min_speed");

        optgroup->append_single_option_line("enable_overhang_bridge_fan");
        optgroup->append_single_option_line("overhang_fan_threshold");
        optgroup->append_single_option_line("overhang_fan_speed");
        optgroup->append_single_option_line("pre_start_fan_time"); // Bambu Studio 02.09.01.70
        optgroup->append_single_option_line("internal_bridge_fan_speed"); // ORCA: Add support for separate internal bridge fan speed control
        optgroup->append_single_option_line("support_material_interface_fan_speed");
        optgroup->append_single_option_line("ironing_fan_speed"); // ORCA: Add support for ironing fan speed control

        // Bambu Studio 02.09.01.70 (Tab.cpp): one group per auxiliary part cooling fan, each with its own early
        // layers and ramp. Whether the optional (left) fan's group shows, and how both are titled, is decided per
        // printer in toggle_options().
        auto build_aux_fan_group = [page](const wxString &group_title, const std::string &initial_layers_key,
                                          const std::string &initial_speed_key, const std::string &full_speed_layer_key,
                                          const std::string &speed_key) {
            auto aux_optgroup = page->new_optgroup(group_title, L"param_cooling_aux_fan");
            Line aux_line = { L("Initial layer fan"), L("Set the auxiliary fan speed for the first few layers") };
            aux_line.label_path = "auxiliary-fan";
            aux_line.append_option(aux_optgroup->get_option(initial_layers_key));
            aux_line.append_option(aux_optgroup->get_option(initial_speed_key));
            aux_optgroup->append_line(aux_line);
            aux_line = { L("Linear ramp up"), L("Auxiliary fan speed will linearly increase from the initial layer speed "
                                                "to the target speed over the specified number of layers") };
            aux_line.label_path = "auxiliary-fan";
            {
                auto opt_layer         = aux_optgroup->get_option(full_speed_layer_key);
                opt_layer.opt.label    = L("At layer");
                opt_layer.opt.sidetext = L("layers");
                aux_line.append_option(opt_layer);
                auto opt_speed      = aux_optgroup->get_option(speed_key);
                opt_speed.opt.label = L("ramp up to");
                aux_line.append_option(opt_speed);
            }
            aux_optgroup->append_line(aux_line);
            return aux_optgroup;
        };
        m_aux_fan_standard_optgroup = build_aux_fan_group(L("Auxiliary part cooling fan"), "close_additional_fan_first_x_layers",
                                                          "first_x_layer_fan_speed", "additional_fan_full_speed_layer",
                                                          "additional_cooling_fan_speed");
        m_aux_fan_optional_optgroup = build_aux_fan_group(L("Auxiliary part cooling fan (left)"), "close_optional_fan_first_x_layers",
                                                          "first_x_layer_optional_fan_speed", "optional_fan_full_speed_layer",
                                                          "optional_cooling_fan_speed");

        optgroup = page->new_optgroup(L("Exhaust fan"),L"param_cooling_exhaust");

        optgroup->append_single_option_line("activate_air_filtration", "air-filtration");

        line = {L("During print"), ""};
        line.append_option(optgroup->get_option("activate_air_filtration_during_print"));
        line.append_option(optgroup->get_option("during_print_exhaust_fan_speed"));
        optgroup->append_line(line);


        line = {L("Complete print"), ""};
        line.append_option(optgroup->get_option("activate_air_filtration_on_completion"));
        line.append_option(optgroup->get_option("complete_print_exhaust_fan_speed"));
        optgroup->append_line(line);
        //BBS
        const PageShp overrides_page = add_filament_overrides_page();
        const int gcode_field_height = 15; // 150
        const int notes_field_height = 25; // 250

        auto edit_custom_gcode_fn = [this](const t_config_option_key& opt_key) { edit_custom_gcode(opt_key); };

    page = add_options_page(L("Advanced"), "custom-gcode_advanced"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Filament start G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("filament_start_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;// 150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "filament_start_gcode"); // G-code sync PR 3

        optgroup = page->new_optgroup(L("Change extrusion role G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("filament_change_extrusion_role_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;// 150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "filament_change_extrusion_role_gcode"); // G-code sync PR 3

        optgroup = page->new_optgroup(L("Filament end G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("filament_end_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;// 150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "filament_end_gcode"); // G-code sync PR 3

    page = add_options_page(L("Multimaterial"), "custom-gcode_multi_material"); // ORCA: icon only visible on placeholders
    const PageShp multimaterial_page = page;
        optgroup = page->new_optgroup(L("Wipe tower parameters"), "param_tower");
        optgroup->append_single_option_line("filament_minimal_purge_on_wipe_tower");
        // Used by the process's tower interface options, on every printer.
        optgroup->append_single_option_line("filament_tower_interface_print_temp");
        optgroup->append_single_option_line("filament_tower_interface_pre_extrusion_dist");
        optgroup->append_single_option_line("filament_tower_interface_pre_extrusion_length");
        optgroup->append_single_option_line("filament_tower_interface_purge_volume");

        optgroup = page->new_optgroup(L("Tool change parameters with single extruder MM printers"), "param_toolchange");
        optgroup->append_single_option_line("filament_loading_speed_start", "semm");
        optgroup->append_single_option_line("filament_loading_speed", "semm");
        optgroup->append_single_option_line("filament_unloading_speed_start", "semm");
        optgroup->append_single_option_line("filament_unloading_speed", "semm");
        optgroup->append_single_option_line("filament_toolchange_delay", "semm");
        optgroup->append_single_option_line("filament_cooling_moves", "semm");
        optgroup->append_single_option_line("filament_cooling_initial_speed", "semm");
        optgroup->append_single_option_line("filament_cooling_final_speed", "semm");
        optgroup->append_single_option_line("filament_stamping_loading_speed");
        optgroup->append_single_option_line("filament_stamping_distance");
        create_line_with_widget(optgroup.get(), "filament_ramming_parameters", "", [this](wxWindow* parent) {

            // ORCA modernize button style
            Button* btn = new Button(parent, _(L("Set")) + " " + dots);
            btn->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);

            auto sizer = new wxBoxSizer(wxHORIZONTAL);
            sizer->Add(btn);

            btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent& e) {
                RammingDialog dlg(this,(m_config->option<ConfigOptionStrings>("filament_ramming_parameters"))->get_at(0));
                if (dlg.ShowModal() == wxID_OK) {
                    load_key_value("filament_ramming_parameters", dlg.get_parameters());
                    update_changed_ui();
                }
            });
            return sizer;
        });

        optgroup = page->new_optgroup(L("Tool change parameters with multi extruder MM printers"), "param_toolchange_multi_extruder");
        optgroup->append_single_option_line("filament_multitool_ramming");
        optgroup->append_single_option_line("filament_multitool_ramming_volume");
        optgroup->append_single_option_line("filament_multitool_ramming_flow");
        // #1052 review S2 (owner): what a Bambu Lab prime tower primes after a change to this filament (the
        // process "Prime volume" is greyed out there); the hotend-change value only on a hotend rack (H2C).
        optgroup->append_single_option_line("filament_prime_volume");
        optgroup->append_single_option_line("filament_prime_volume_nc");
        // BBS: flush settings and extruder-change long retraction (BBL machines such as H2D). Upstream
        // shows these on its own "Multi Filament" page, in this order; this group is the fork's nearest
        // equivalent. Only one flush temperature line shows: the Fast one when the process's
        // purge mode (prime_volume_mode) is Fast on a printer that supports it (toggle_options), as Bambu Studio's purge-mode switch does.
        optgroup->append_single_option_line("filament_flush_temp");
        optgroup->append_single_option_line("filament_flush_temp_fast");
        optgroup->append_single_option_line("filament_flush_volumetric_speed");
        optgroup->append_single_option_line("long_retractions_when_ec", "", 0);
        optgroup->append_single_option_line("retraction_distances_when_ec", "", 0);
        // BBS 2.9.1 (Tab.cpp 4829-4844, 4933-4936): the prime tower's nozzle-change ramming of the outgoing
        // filament (two-nozzle and rack printers), extruder change and hotend change side by side.
        {
            Line ramming_line = { L("Filament ramming length"), L("Filament length used in ramming.") };
            ramming_line.append_option(optgroup->get_option("filament_change_length"));
            ramming_line.append_option(optgroup->get_option("filament_change_length_nc"));
            optgroup->append_line(ramming_line);
            ramming_line = { L("Travel time after ramming"), L("A reverse travel movement after ramming.") };
            ramming_line.append_option(optgroup->get_option("filament_ramming_travel_time"));
            ramming_line.append_option(optgroup->get_option("filament_ramming_travel_time_nc"));
            optgroup->append_line(ramming_line);
            ramming_line = { L("Ramming volumetric speed"), L("The maximum volumetric speed for ramming, where -1 means using the maximum volumetric speed.") };
            ramming_line.append_option(optgroup->get_option("filament_ramming_volumetric_speed"));
            ramming_line.append_option(optgroup->get_option("filament_ramming_volumetric_speed_nc"));
            optgroup->append_line(ramming_line);
            ramming_line = { L("Precooling target temperature"), L("Precooling target temperature during ramming.") };
            ramming_line.append_option(optgroup->get_option("filament_pre_cooling_temperature"));
            ramming_line.append_option(optgroup->get_option("filament_pre_cooling_temperature_nc"));
            optgroup->append_line(ramming_line);
            optgroup->append_single_option_line("filament_idle_travel_cooling_enabled");
        }

    page = add_options_page(L("Dependencies"), "advanced");
        optgroup = page->new_optgroup(L("Compatible printers"), "param_dependencies_printers");
        create_line_with_widget(optgroup.get(), "compatible_printers", "", [this](wxWindow* parent) {
            return compatible_widget_create(parent, m_compatible_printers);
        });

        option = optgroup->get_option("compatible_printers_condition");
        option.opt.full_width = true;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Compatible process profiles"), "param_dependencies_presets");
        create_line_with_widget(optgroup.get(), "compatible_prints", "", [this](wxWindow* parent) {
            return compatible_widget_create(parent, m_compatible_prints);
        });

        option = optgroup->get_option("compatible_prints_condition");
        option.opt.full_width = true;
        optgroup->append_single_option_line(option);

    page = add_options_page(L("Notes"), "custom-gcode_note"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Notes"),"note", 0);
        optgroup->label_width = 0;
        option = optgroup->get_option("filament_notes");
        option.opt.full_width = true;
        option.opt.height = notes_field_height;// 250;
        optgroup->append_single_option_line(option);

        //build_preset_description_line(optgroup.get());

    register_flow_variant_view(
        ConfigFlowDomain::Filament,
        {filament_page, cooling_page, overrides_page, multimaterial_page},
        []() -> const std::vector<std::string>& { return filament_flow_variant_options(); },
        [](const std::string& key) { return is_filament_flow_variant_option(key); });
}

// Edge: what the adaptive flow table is shown against: the current process's outer wall line and layer height, and the
// filament's own limit of the flow type on the page.
void TabFilament::update_adaptive_flow_table()
{
    auto* field = m_active_page ? dynamic_cast<FlowTableField*>(m_active_page->get_field("filament_adaptive_flow_table")) : nullptr;
    if (field == nullptr || m_config == nullptr || m_preset_bundle == nullptr)
        return;
    const unsigned int        variant = (unsigned int) flow_variant_view_index();
    const DynamicPrintConfig& print   = m_preset_bundle->prints.get_edited_preset().config;
    const auto*               nozzles = m_preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    const double              nozzle  = nozzles != nullptr && !nozzles->values.empty() ? nozzles->values.front() : 0.4;
    FlowTableField::Context   context;
    context.line_width = process_outer_wall_line_width(print, nozzle);
    if (const auto* ratio = m_config->option<ConfigOptionFloats>("filament_flow_ratio"); ratio != nullptr && !ratio->values.empty())
        context.flow_ratio = ratio->get_at(variant);
    if (!(context.flow_ratio > 0.))
        context.flow_ratio = 1.;
    const auto*  coefficients = m_config->option<ConfigOptionStrings>("volumetric_speed_coefficients");
    const auto*  max_flow     = m_config->option<ConfigOptionFloats>("filament_max_volumetric_speed");
    context.fallback = default_adaptive_flow_rows(coefficients != nullptr && !coefficients->values.empty() ? coefficients->get_at(variant) : std::string(),
                                                  max_flow != nullptr && !max_flow->values.empty() ? max_flow->get_at(variant) : 0.,
                                                  print.has("layer_height") ? print.opt_float("layer_height") : 0.2, context.line_width, nozzle);
    field->set_context(context);
    field->on_from_test = [this]() {
        // A row measured with Calibration > Max flowrate goes into the preset that is open here.
        MaxFlowResultDialog::show(this, m_preset_bundle->filaments.get_edited_preset().name);
    };
}

// Reload current config (aka presets->edited_preset->config) into the UI fields.
void TabFilament::reload_config()
{
    refresh_flow_variant_view();
    update_adaptive_flow_table();
    this->compatible_widget_reload(m_compatible_printers);
    this->compatible_widget_reload(m_compatible_prints);
    Tab::reload_config();
    update_price_note();
    update_makeup_note();
    update_nozzle_values_note();
}

wxSizer* TabFilament::price_note_create_widget(wxWindow* parent)
{
    const int em = em_unit(parent);
    auto* vsizer = new wxBoxSizer(wxVERTICAL);
    m_price_note = new wxStaticText(parent, wxID_ANY, wxEmptyString);
    m_price_note->SetFont(wxGetApp().normal_font());
    vsizer->Add(m_price_note, 0, wxEXPAND);

    auto* hsizer = new wxBoxSizer(wxHORIZONTAL);
    auto add_button = [parent, hsizer, em](const wxString& label, const wxString& tip, std::function<void()> on_click) {
        auto* btn = new Button(parent, label);
        btn->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
        btn->SetToolTip(tip);
        btn->Bind(wxEVT_BUTTON, [on_click](wxCommandEvent&) { on_click(); });
        hsizer->Add(btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT | wxTOP, em / 2);
    };
    add_button(_L("Set my price") + dots,
               _L("Your own price per kilogram for this filament on every printer and nozzle (or for this preset only). "
                  "Kept on this computer, never in the preset or in project files."),
               [this, parent]() { edit_filament_price(parent, *m_presets); });
    add_button(_L("Costs") + dots, _L("Your filament prices and machine rates, in one window"),
               [parent]() { show_costs_dialog(parent, CostsDialog::Page::Filaments); });
    vsizer->Add(hsizer, 0);
    update_price_note();
    return vsizer;
}

wxSizer* TabFilament::makeup_create_widget(wxWindow* parent)
{
    const int em = em_unit(parent);
    auto* hsizer = new wxBoxSizer(wxHORIZONTAL);
    auto* label = new wxStaticText(parent, wxID_ANY, _L("Colour make-up") + ":");
    label->SetFont(wxGetApp().normal_font());
    label->SetToolTip(_L("The colours, proportions and rotation of the filament slot being edited. "
                         "Visual only: it changes how the print looks in Showcase and Preview, not the G-code."));
    hsizer->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, em);
    m_makeup_note = new wxStaticText(parent, wxID_ANY, wxEmptyString);
    m_makeup_note->SetFont(wxGetApp().normal_font());
    hsizer->Add(m_makeup_note, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, em / 2);
    auto* btn = new Button(parent, _L("Edit") + dots);
    btn->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    btn->SetToolTip(_L("Open the colour dialog of this filament slot, with the colour make-up editor"));
    btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        Sidebar& sidebar = wxGetApp().sidebar();
        const int slot = sidebar.editing_filament_index();
        auto& combos = sidebar.combos_filament();
        if (slot >= 0 && size_t(slot) < combos.size())
            combos[size_t(slot)]->ChangeExtruderColor();
        update_makeup_note();
    });
    hsizer->Add(btn, 0, wxALIGN_CENTER_VERTICAL);
    update_makeup_note();
    return hsizer;
}

void TabFilament::update_makeup_note()
{
    if (m_makeup_note == nullptr)
        return;
    wxString text;
    const int slot = wxGetApp().sidebar().editing_filament_index();
    const DynamicPrintConfig& project = m_preset_bundle->project_config;
    if (slot < 0)
        text = _L("Choose a filament in the sidebar to see its colour make-up.");
    else {
        const FilamentColor color = FilamentColorUtils::GetFilamentColorFromConfig(&project, size_t(slot), "#26A69A");
        const FilamentColorUtils::ColourMakeUp makeUp = FilamentColorUtils::GetColourMakeUp(&project, size_t(slot));
        if (color.NormalizedMode() == FilamentColorMode::Gradient)
            text = wxString::Format(_L("Filament %d: gradient, %d colours, %d mm + %d mm transition"), slot + 1,
                                    int(color.colors.size()), int(std::lround(MultiColour::gradient_dwell_mm(makeUp.dwell))),
                                    int(std::lround(MultiColour::gradient_transition_mm(makeUp.transition))));
        else if (color.colors.size() < 2)
            text = wxString::Format(_L("Filament %d: one colour"), slot + 1);
        else {
            const int count = std::min<int>(int(color.colors.size()), MultiColour::MAX_COLOURS);
            const auto share = MultiColour::parse_split(makeUp.split, count);
            const auto percent = MultiColour::quantize_percent(share, count);
            wxString parts;
            for (int i = 0; i < count; ++i)
                parts += (i == 0 ? wxString() : wxString("/")) + wxString::Format("%d%%", percent[size_t(i)]);
            text = wxString::Format(_L("Filament %d: %d colours, %s, rotation %d\xC2\xB0"), slot + 1, count, parts,
                                    int(std::lround(makeUp.angle)));
            if (makeUp.twist != 0.)
                text += wxString::Format(_L(", twist %d\xC2\xB0/m"), int(std::lround(makeUp.twist)));
        }
    }
    if (m_makeup_note->GetLabel() == text)
        return;
    m_makeup_note->SetLabel(text);
    m_makeup_note->SetToolTip(text);
    if (wxWindow* parent = m_makeup_note->GetParent())
        parent->Layout();
}

void TabFilament::update_price_note()
{
    if (m_price_note == nullptr || m_presets == nullptr)
        return;
    const wxString text = filament_price_note(edited_filament_price(*m_presets));
    if (m_price_note->GetLabel() == text)
        return;
    m_price_note->SetLabel(text);
    m_price_note->SetToolTip(text);
    m_price_note->Wrap(em_unit(m_price_note) * 45);
    if (wxWindow* parent = m_price_note->GetParent())
        parent->Layout();
}

// ---- Per-nozzle process P5: the Nozzle size switch and the Values per nozzle table ----------------------------

std::vector<double> TabFilament::nozzle_size_choices() const
{
    // The usual sizes, then any other size the printer has (heads and rack nozzles) or the filament names.
    std::vector<double> sizes { 0.2, 0.4, 0.6, 0.8 };
    auto add = [&sizes](double d) {
        if (d > 0. && std::none_of(sizes.begin(), sizes.end(), [d](double s) { return same_nozzle_diameter(s, d); }))
            sizes.push_back(d);
    };
    if (m_preset_bundle != nullptr) {
        const DynamicPrintConfig printer = m_preset_bundle->printer_config_with_project_sizes(); // P7
        if (const auto* nozzles = printer.option<ConfigOptionFloats>("nozzle_diameter"))
            for (double d : nozzles->values)
                add(d);
        for (const std::vector<RackNozzle>& rack : extruder_rack_nozzles(printer))
            for (const RackNozzle& nozzle : rack)
                add(nozzle.diameter);
    }
    if (m_config != nullptr)
        if (const auto* text = m_config->option<ConfigOptionStrings>("filament_nozzle_variants"); text != nullptr && !text->values.empty())
            for (double d : filament_nozzle_variant_diameters(text->values.front()))
                add(d);
    std::sort(sizes.begin(), sizes.end());
    return sizes;
}

int TabFilament::size_view_flow_mode() const
{
    if (!m_flow_variant_view || m_flow_variant_view->edit_scope == FlowVariantView::EditScope::Both)
        return -1;
    return m_flow_variant_view->selected_mode == FLOW_MODE_HIGH_FLOW ? int(fvtHighFlow) : int(fvtStandard);
}

void TabFilament::rebuild_size_view()
{
    if (!m_flow_variant_view || m_config == nullptr)
        return;
    const double        size   = m_flow_variant_view->selected_size;
    DynamicPrintConfig* target = m_config;
    if (size > 0.) {
        if (!m_size_view)
            m_size_view = std::make_unique<DynamicPrintConfig>();
        *m_size_view = *m_config;
        apply_filament_nozzle_size_view(*m_size_view, size, size_view_flow_mode());
        target = m_size_view.get();
    }
    // The flow pages' fields read and write the view (or the preset again, with All).
    for (const PageShp& page : m_flow_variant_view->pages) {
        page->set_config(target);
        for (const ConfigOptionsGroupShp& group : page->m_optgroups)
            group->set_config(target);
    }
    if (!(size > 0.))
        m_size_view.reset();
}

void TabFilament::after_flow_variant_view_refresh() { rebuild_size_view(); }

#ifdef EDGE_PYTHON_PLUGINS
bool TabFilament::shows_nozzle_size_view() const
{
    return m_size_view && m_flow_variant_view && m_flow_variant_view->selected_size > 0.;
}
#endif

bool TabFilament::on_nozzle_size_value_change(const std::string& opt_key)
{
    if (!m_size_view || !m_flow_variant_view || m_config == nullptr || !(m_flow_variant_view->selected_size > 0.))
        return false;
    const double size = m_flow_variant_view->selected_size;
    std::string  key  = opt_key;
    int          idx  = -1;
    if (const size_t hash = key.find('#'); hash != std::string::npos) {
        idx = std::atoi(key.c_str() + hash + 1);
        key = key.substr(0, hash);
    }
    if (!is_filament_nozzle_size_key(key))
        return false;
    const auto* view_opt = dynamic_cast<const ConfigOptionVectorBase*>(m_size_view->option(key));
    if (view_opt == nullptr || view_opt->size() == 0)
        return false;
    const bool per_mode = m_flow_variant_view->is_option(key) && view_opt->size() > 1;
    if (idx < 0)
        idx = per_mode ? int(flow_variant_view_index()) : 0;
    idx = std::min(idx, int(view_opt->size()) - 1);
    const std::string value = view_opt->vserialize()[size_t(idx)];

    // Kept for the shown flow type when the value is kept per flow type; for both in Both.
    const bool both = m_flow_variant_view->edit_scope == FlowVariantView::EditScope::Both;
    const int  flow = per_mode && !both ? size_view_flow_mode() : -1;
    const auto* text_opt = m_config->option<ConfigOptionStrings>("filament_nozzle_variants");
    const std::string text = text_opt != nullptr && !text_opt->values.empty() ? text_opt->values.front() : std::string();
    std::string rest = set_filament_nozzle_value(text, 0, size, flow, key, std::string());
    if (both && per_mode) {
        rest = set_filament_nozzle_value(rest, 0, size, int(fvtStandard), key, std::string());
        rest = set_filament_nozzle_value(rest, 0, size, int(fvtHighFlow), key, std::string());
    }
    // A value equal to what the size shows without it (the filament's own, or a flow type's value) is not kept.
    DynamicPrintConfig without = *m_config;
    without.set_key_value("filament_nozzle_variants", new ConfigOptionStrings { rest });
    apply_filament_nozzle_size_view(without, size, size_view_flow_mode());
    const auto* inherited = dynamic_cast<const ConfigOptionVectorBase*>(without.option(key));
    const bool  same      = inherited != nullptr && size_t(idx) < inherited->size() && inherited->vserialize()[size_t(idx)] == value;
    std::string result    = rest;
    if (!same) {
        if (const std::string error = validate_filament_nozzle_value(key, value); !error.empty()) {
            show_error(this, format_wxstr(_L("This value cannot be kept for the %1% mm nozzle: %2%"), format_nozzle_diameter_word(size), error));
            rebuild_size_view();
            Tab::reload_config();
            return true;
        }
        result = set_filament_nozzle_value(rest, 0, size, flow, key, value);
    }
    if (result != text) {
        m_config->set_key_value("filament_nozzle_variants", new ConfigOptionStrings { result });
        BOOST_LOG_TRIVIAL(info) << "per-nozzle filament values: " << key << " for " << size << " mm -> \"" << result << "\"";
    }
    rebuild_size_view();
    update_dirty();
    update_nozzle_values_note();
    // The plater and the slicer see the stored key change like any other edit.
    Tab::on_value_change("filament_nozzle_variants", boost::any(result));
    return true;
}

void TabFilament::adjust_options_list()
{
    if (!m_size_view || !m_flow_variant_view || m_config == nullptr)
        return;
    // Only the values of the selected size are marked: modified (and not the system value) where the size has its
    // own value, plain elsewhere. The revert button of a marked value removes the size's value again.
    for (const PageShp& page : m_flow_variant_view->pages)
        for (const ConfigOptionsGroupShp& group : page->m_optgroups)
            for (const auto& option : group->opt_map()) {
                const std::string& key = option.second.first;
                if (!is_filament_nozzle_size_key(key))
                    continue;
                const auto* view_opt = dynamic_cast<const ConfigOptionVectorBase*>(m_size_view->option(key));
                const auto* base_opt = dynamic_cast<const ConfigOptionVectorBase*>(m_config->option(key));
                if (view_opt == nullptr || base_opt == nullptr)
                    continue;
                const size_t i       = size_t(std::max(0, option.second.second));
                const bool   differs = i < view_opt->size() && i < base_opt->size() && view_opt->vserialize()[i] != base_opt->vserialize()[i];
                int          flags   = m_opt_status_value;
                if (differs)
                    flags &= ~(osInitValue | osSystemValue);
                m_options_list[key] = flags;
                if (option.first != key)
                    m_options_list[option.first] = flags;
            }
}

std::vector<wxString> TabFilament::printer_tool_labels() const
{
    std::vector<wxString> labels;
    if (m_preset_bundle == nullptr)
        return labels;
    const DynamicPrintConfig  printer = m_preset_bundle->printer_config_with_project_sizes(); // P7
    const auto*               nozzles = printer.option<ConfigOptionFloats>("nozzle_diameter");
    if (nozzles == nullptr)
        return labels;
    int        extruder_count = 0;
    const bool sided          = nozzles->values.size() == 2 && printer.support_different_extruders(extruder_count);
    for (size_t e = 0; e < nozzles->values.size(); ++e) {
        wxString label = wxString::Format("T%d", int(e + 1));
        if (sided)
            label += " (" + (e == 0 ? _L("Left") : _L("Right")) + ")";
        label += " " + from_u8(format_nozzle_diameter_word(nozzles->values[e])) + " mm";
        labels.push_back(label);
    }
    return labels;
}

wxSizer* TabFilament::nozzle_values_create_widget(wxWindow* parent)
{
    const int em     = em_unit(parent);
    auto*     vsizer = new wxBoxSizer(wxVERTICAL);
    m_nozzle_values_note = new wxStaticText(parent, wxID_ANY, wxEmptyString);
    m_nozzle_values_note->SetFont(wxGetApp().normal_font());
    vsizer->Add(m_nozzle_values_note, 0, wxEXPAND);
    auto* btn = new Button(parent, _L("Values per nozzle table") + dots);
    btn->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    btn->SetToolTip(_L("Every value this filament takes on particular nozzles, in one table. Values for one tool are set "
                       "here: tools are numbered as on the printer, T1 to Tn (the G-code counts the same tools from 0, so T1 "
                       "is T0 in the G-code)."));
    btn->Bind(wxEVT_BUTTON, [this, parent](wxCommandEvent&) { edit_nozzle_values_table(parent); });
    vsizer->Add(btn, 0, wxTOP, em / 2);
    update_nozzle_values_note();
    return vsizer;
}

void TabFilament::update_nozzle_values_note()
{
    if (m_nozzle_values_note == nullptr || m_config == nullptr)
        return;
    const auto*       text_opt = m_config->option<ConfigOptionStrings>("filament_nozzle_variants");
    const std::string text     = text_opt != nullptr && !text_opt->values.empty() ? text_opt->values.front() : std::string();
    std::vector<std::string>           errors;
    std::vector<FilamentNozzleVariant> variants = parse_filament_nozzle_variants(text, &errors);
    wxString note;
    for (const FilamentNozzleVariant& v : variants) {
        wxString selector;
        auto add = [&selector](const wxString& word) { selector += (selector.empty() ? "" : " ") + word; };
        if (v.tool > 0)
            add(wxString::Format("T%d", v.tool));
        if (v.diameter > 0.)
            add(from_u8(format_nozzle_diameter_word(v.diameter)) + " mm");
        if (v.flow_mode == int(fvtStandard))
            add(_L("Standard flow"));
        else if (v.flow_mode == int(fvtHighFlow))
            add(_L("High flow"));
        wxString values;
        for (const auto& [key, value] : v.values) {
            const ConfigOptionDef* def   = print_config_def.get(key);
            const wxString         label = def != nullptr && !def->label.empty() ? _(def->label) : from_u8(key);
            values += (values.empty() ? "" : ", ") + label + " " + from_u8(value);
        }
        note += (note.empty() ? "" : "\n") + selector + ": " + values;
    }
    if (note.empty())
        note = _L("None. Choose a nozzle size with the Nozzle size switch above the settings to give this filament its own values "
                  "on that size.");
    for (const std::string& problem : validate_filament_nozzle_variants(text))
        note += "\n" + _L("Not used") + ": " + from_u8(problem);
    if (m_nozzle_values_note->GetLabel() == note)
        return;
    m_nozzle_values_note->SetLabel(note);
    m_nozzle_values_note->SetToolTip(note);
    m_nozzle_values_note->Wrap(em_unit(m_nozzle_values_note) * 45);
    if (wxWindow* parent = m_nozzle_values_note->GetParent())
        parent->Layout();
}

void TabFilament::edit_nozzle_values_table(wxWindow* parent)
{
    if (m_config == nullptr)
        return;
    const auto*       text_opt = m_config->option<ConfigOptionStrings>("filament_nozzle_variants");
    const std::string text     = text_opt != nullptr && !text_opt->values.empty() ? text_opt->values.front() : std::string();
    FilamentNozzleValuesDialog dlg(parent, text, printer_tool_labels(), nozzle_size_choices());
    if (dlg.ShowModal() != wxID_OK)
        return;
    const std::string result = dlg.text();
    if (result == text)
        return;
    m_config->set_key_value("filament_nozzle_variants", new ConfigOptionStrings { result });
    update_dirty();
    Tab::on_value_change("filament_nozzle_variants", boost::any(result));
    // The size switch may offer another size now, and the shown size's values may have changed.
    refresh_flow_variant_view();
    Tab::reload_config();
    update_nozzle_values_note();
    update_changed_ui();
    toggle_options();
    m_parent->Layout();
}

//void TabFilament::update_volumetric_flow_preset_hints()
//{
//    wxString text;
//    try {
//        text = from_u8(PresetHints::maximum_volumetric_flow_description(*m_preset_bundle));
//    } catch (std::exception &ex) {
//        text = _(L("Volumetric flow hints not available")) + "\n\n" + from_u8(ex.what());
//    }
//    m_volumetric_speed_description_line->SetText(text);
//}

void TabFilament::update_description_lines()
{
    Tab::update_description_lines();

    if (!m_active_page)
        return;

    if (m_active_page->title() == "Cooling" && m_cooling_description_line)
        m_cooling_description_line->SetText(from_u8(PresetHints::cooling_description(m_presets->get_edited_preset())));
    //BBS
    //if (m_active_page->title() == "Filament" && m_volumetric_speed_description_line)
    //    this->update_volumetric_flow_preset_hints();
}

void TabFilament::toggle_options()
{
    if (!m_active_page)
        return;
    update_gcode_sync_widgets(); // G-code sync PR 3
    // Per-nozzle process P5: fields the size view locked come back first; the rules below and the lock at the end
    // still decide.
    for (const std::string& key : m_size_locked)
        toggle_option(key, true);
    m_size_locked.clear();
    bool is_BBL_printer = false;
    if (m_preset_bundle) {
      is_BBL_printer =
          wxGetApp().preset_bundle->is_bbl_vendor();
    }

    auto cfg = m_preset_bundle->printers.get_edited_preset().config;
    if (m_active_page->title() == L("Cooling")) {
      bool has_enable_overhang_bridge_fan = m_config->opt_bool("enable_overhang_bridge_fan", 0);
      for (auto el : {"overhang_fan_speed", "overhang_fan_threshold", "internal_bridge_fan_speed"}) // ORCA: Add support for separate internal bridge fan speed control
            toggle_option(el, has_enable_overhang_bridge_fan);

      // Bambu Studio 02.09.01.70: the pre-start time works with the overhang fan; EDGE: and only while the printer's own
      // fan speed-up time (FanMover) is 0, which then moves the overhang fan commands instead.
      const auto *fan_speedup_time = cfg.option<ConfigOptionFloat>("fan_speedup_time");
      toggle_option("pre_start_fan_time", has_enable_overhang_bridge_fan && (fan_speedup_time == nullptr || fan_speedup_time->value == 0.));

      const bool has_aux_fan = cfg.opt_bool("auxiliary_fan");
      for (auto el : { "additional_cooling_fan_speed", "close_additional_fan_first_x_layers", "first_x_layer_fan_speed",
                       "additional_fan_full_speed_layer" })
          toggle_option(el, has_aux_fan);

      // Bambu Studio 02.09.01.70 (Tab.cpp:5217-5245): only printers whose optional auxiliary fan is driven separately
      // (the H3C) get its group. Left and right are labels only: the settings belong to the standard and the optional fan.
      {
          const std::vector<AuxFanSlot> slots = collect_aux_fan_slots(cfg);
          const bool show_optional = has_aux_fan && slots.size() > 1 && slots.back().independent;
          for (auto el : { "close_optional_fan_first_x_layers", "first_x_layer_optional_fan_speed", "optional_fan_full_speed_layer",
                           "optional_cooling_fan_speed" })
              toggle_line(el, show_optional);
          FanDirection standard_side = fdRight;
          if (const ConfigOption *side_opt = cfg.option("aux_fan_standard_side"))
              standard_side = FanDirection(side_opt->getInt());
          if (m_aux_fan_standard_optgroup && m_aux_fan_standard_optgroup->stb) {
              wxString title = _L("Auxiliary part cooling fan");
              if (show_optional)
                  title = standard_side == fdLeft ? _L("Auxiliary part cooling fan (left)") : _L("Auxiliary part cooling fan (right)");
              m_aux_fan_standard_optgroup->set_name(title);
          }
          if (show_optional && m_aux_fan_optional_optgroup && m_aux_fan_optional_optgroup->stb)
              m_aux_fan_optional_optgroup->set_name(standard_side == fdLeft ? _L("Auxiliary part cooling fan (right)")
                                                                            : _L("Auxiliary part cooling fan (left)"));
      }

      // Orca #13228: the exhaust fan speeds apply only where their override is on.
      bool activate_air_filtration = m_config->opt_bool("activate_air_filtration", 0);
      toggle_option("activate_air_filtration_during_print", activate_air_filtration);
      toggle_option("activate_air_filtration_on_completion", activate_air_filtration);
      toggle_option("during_print_exhaust_fan_speed", activate_air_filtration && m_config->opt_bool("activate_air_filtration_during_print", 0));
      toggle_option("complete_print_exhaust_fan_speed", activate_air_filtration && m_config->opt_bool("activate_air_filtration_on_completion", 0));

      // Orca: toggle dont slow down for external perimeters if
      bool has_slow_down_for_layer_cooling = m_config->opt_bool("slow_down_for_layer_cooling", 0);
      toggle_option("dont_slow_down_outer_wall", has_slow_down_for_layer_cooling);

      // ORCA: First layer fan speed override only makes sense when no layers are gated off ("No cooling for
      // the first" == 0). Otherwise the override would set layer 0 to a non-zero value while the gate forces
      // layers 1..N-1 to zero, producing a confusing non-monotonic profile. When the gate is active we both
      // grey out the UI line and force the underlying value to -1 so the cooling buffer never enters the
      // override branch.
      const int close_fan_first_n = m_config->opt_int("close_fan_the_first_x_layers", 0);
      const bool initial_layer_fan_speed_enabled = close_fan_first_n <= 0;
      toggle_line("initial_layer_fan_speed", initial_layer_fan_speed_enabled);
      if (!initial_layer_fan_speed_enabled) {
          if (auto* opt = dynamic_cast<const ConfigOptionInts*>(m_config->option("initial_layer_fan_speed"))) {
              bool needs_reset = false;
              for (int v : opt->values) {
                  if (v != -1) { needs_reset = true; break; }
              }
              if (needs_reset) {
                  std::vector<int> reset_values(opt->values.size(), -1);
                  m_config->set_key_value("initial_layer_fan_speed", new ConfigOptionInts(reset_values));
                  update_dirty();
                  reload_config();
              }
          }
      }
    }
    if (m_active_page->title() == L("Filament"))
    {
        const int variant_index = int(flow_variant_view_index());
        bool pa = m_config->opt_bool("enable_pressure_advance", variant_index);
        toggle_option("pressure_advance", pa);

        // Edge: adaptive volumetric speed takes the user's own table, so it no longer needs the coefficients of a
        // calibrated profile (Orca #12688). The table shows while it is on.
        {
            const auto *adaptive = m_config->option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed");
            const bool  adaptive_on = adaptive != nullptr && !adaptive->values.empty() && !adaptive->is_nil(size_t(variant_index)) &&
                                      adaptive->get_at(size_t(variant_index));
            toggle_line("filament_adaptive_flow_table", adaptive_on);
            update_adaptive_flow_table();
        }

        // BBS: 控制床温选项的显示
        auto support_multi_bed_types = is_BBL_printer || cfg.opt_bool("support_multi_bed_types");
        bool is_snapmaker_u1 = false;
        const Preset& printer_preset = m_preset_bundle->printers.get_edited_preset();
        is_snapmaker_u1 = boost::icontains(printer_preset.name, "Snapmaker U1");
        if (auto printer_model_opt = cfg.option<ConfigOptionString>("printer_model")) {
            std::string printer_model = printer_model_opt->value;
            is_snapmaker_u1 = is_snapmaker_u1 || (boost::icontains(printer_model, "Snapmaker") && boost::icontains(printer_model, "U1"));
        }
        if (Line* hot_plate_line = get_line("hot_plate_temp_initial_layer")) {
            hot_plate_line->label = is_snapmaker_u1
                ? _L("Smooth PEI Plate")
                : _L("Smooth High Temp Plate");
        }
        // Cool Plate row: U1 default list names this plate "Cool Plate"; U1 with
        // support_multi_bed_types and every non-U1 list name it "Smooth Cool Plate".
        if (Line* cool_plate_line = get_line("cool_plate_temp_initial_layer")) {
            cool_plate_line->label = (is_snapmaker_u1 && !support_multi_bed_types)
                ? _L("Cool Plate")
                : _L("Smooth Cool Plate");
        }
        // Supertack slot: U1 renames btSuperTack to "Cool Steel Plate"; keep the filament
        // temperature row in sync with the bed-type combobox so the names match.
        if (Line* supertack_line = get_line("supertack_plate_temp_initial_layer")) {
            supertack_line->label = is_snapmaker_u1
                ? _L("Cool Steel Plate")
                : _L("Cool Plate (SuperTack)");
            supertack_line->label_tooltip = _L("Bed temperature when this plate is installed. A value of 0 means the filament does not support printing on this plate.");
        }
        if (is_snapmaker_u1 && !support_multi_bed_types) {
            // U1 default shows its 3 plates + Cool Plate (Edge); Cool Steel Plate only appears with support_multi_bed_types
            toggle_line("supertack_plate_temp_initial_layer", false);
            toggle_line("supertack_plate_temp", false);
            toggle_line("cool_plate_temp_initial_layer", true);
            toggle_line("cool_plate_temp", true);
            toggle_line("textured_cool_plate_temp_initial_layer", false);
            toggle_line("textured_cool_plate_temp", false);
            toggle_line("eng_plate_temp_initial_layer", false);
            toggle_line("eng_plate_temp", false);
            toggle_line("hot_plate_temp_initial_layer", true);
            toggle_line("hot_plate_temp", true);
            toggle_line("textured_plate_temp_initial_layer", true);
            toggle_line("textured_plate_temp", true);
            toggle_line("graphic_effect_plate_temp_initial_layer", true);
            toggle_line("graphic_effect_plate_temp", true);
        } else if (support_multi_bed_types) {
            // u1 has 7 plates
            toggle_line("supertack_plate_temp_initial_layer", true);
            toggle_line("supertack_plate_temp", true);
            toggle_line("cool_plate_temp_initial_layer", true);
            toggle_line("cool_plate_temp", true);
            toggle_line("textured_cool_plate_temp_initial_layer", true);
            toggle_line("textured_cool_plate_temp", true);
            toggle_line("eng_plate_temp_initial_layer", true);
            toggle_line("eng_plate_temp", true);
            toggle_line("hot_plate_temp_initial_layer", true);
            toggle_line("hot_plate_temp", true);
            toggle_line("textured_plate_temp_initial_layer", true);
            toggle_line("textured_plate_temp", true);
            toggle_line("graphic_effect_plate_temp_initial_layer", is_snapmaker_u1);
            toggle_line("graphic_effect_plate_temp", is_snapmaker_u1);
        } else {
            BedType curr_bed_type = m_preset_bundle->printers.get_edited_preset().get_default_bed_type(m_preset_bundle);
            toggle_line("supertack_plate_temp_initial_layer", curr_bed_type == btSuperTack);
            toggle_line("supertack_plate_temp", curr_bed_type == btSuperTack);
            toggle_line("cool_plate_temp_initial_layer", curr_bed_type == btPC);
            toggle_line("cool_plate_temp", curr_bed_type == btPC);
            toggle_line("textured_cool_plate_temp_initial_layer", curr_bed_type == btPCT);
            toggle_line("textured_cool_plate_temp", curr_bed_type == btPCT);
            toggle_line("eng_plate_temp_initial_layer", curr_bed_type == btEP);
            toggle_line("eng_plate_temp", curr_bed_type == btEP);
            toggle_line("hot_plate_temp_initial_layer", curr_bed_type == btPEI);
            toggle_line("hot_plate_temp", curr_bed_type == btPEI);
            toggle_line("textured_plate_temp_initial_layer", curr_bed_type == btPTE);
            toggle_line("textured_plate_temp", curr_bed_type == btPTE);
            toggle_line("graphic_effect_plate_temp_initial_layer", curr_bed_type == btGESP);
            toggle_line("graphic_effect_plate_temp", curr_bed_type == btGESP);
        }



        // Orca: adaptive pressure advance and calibration model
        // If PA is not enabled, disable adaptive pressure advance and hide the model section
        // If adaptive PA is not enabled, hide the adaptive PA model section
        toggle_option("adaptive_pressure_advance", pa);
        toggle_option("adaptive_pressure_advance_overhangs", pa);
        bool has_adaptive_pa = m_config->opt_bool("adaptive_pressure_advance", 0);
        toggle_line("adaptive_pressure_advance_overhangs", has_adaptive_pa && pa);
        toggle_line("adaptive_pressure_advance_model", has_adaptive_pa && pa);
        toggle_line("adaptive_pressure_advance_bridges", has_adaptive_pa && pa);

        bool is_pellet_printer = cfg.opt_bool("pellet_modded_printer");
        toggle_line("pellet_flow_coefficient", is_pellet_printer);
        toggle_line("filament_diameter", !is_pellet_printer);

        bool support_chamber_temp_control = this->m_preset_bundle->printers.get_edited_preset().config.opt_bool("support_chamber_temp_control");
        toggle_line("chamber_temperatures", support_chamber_temp_control);
    }
    if (m_active_page->title() == L("Setting Overrides"))
        update_filament_overrides_page(&cfg);

    if (m_active_page->title() == L("Multimaterial")) {
        // Orca: hide specific settings for BBL printers
        for (auto el : {"filament_minimal_purge_on_wipe_tower", "filament_loading_speed_start", "filament_loading_speed",
                        "filament_unloading_speed_start", "filament_unloading_speed", "filament_toolchange_delay", "filament_cooling_moves",
                        "filament_cooling_initial_speed", "filament_cooling_final_speed"})
            toggle_option(el, !is_BBL_printer);

        bool multitool_ramming = m_config->opt_bool("filament_multitool_ramming", int(flow_variant_view_index()));
        toggle_option("filament_multitool_ramming_volume", multitool_ramming);
        toggle_option("filament_multitool_ramming_flow", multitool_ramming);

        // BBS: the G-code reads filament_flush_temp_fast instead of filament_flush_temp in Fast purge mode (the process's
        // prime_volume_mode, on a printer that supports it: effective_prime_volume_mode()).
        const ConfigOption *prime_volume_mode = m_preset_bundle->prints.get_edited_preset().config.option("prime_volume_mode");
        const ConfigOption *fast_supported    = cfg.option("support_fast_purge_mode");
        const bool          fast_purge        = prime_volume_mode != nullptr && prime_volume_mode->getInt() == int(PrimeVolumeMode::pvmFast) &&
                                    fast_supported != nullptr && fast_supported->getBool();
        toggle_line("filament_flush_temp", !fast_purge);
        toggle_line("filament_flush_temp_fast", fast_purge);
        // Bambu Studio Tab.cpp:5462: Saving primes 15 mm3 whatever the filament's prime volumes say.
        const bool prime_saving = prime_volume_mode != nullptr && prime_volume_mode->getInt() == int(PrimeVolumeMode::pvmSaving);
        // Bambu Studio 2.9.1 (Tab.cpp:5276-5281): the firmware interface purge exists where Bambu offers the tower
        // interface features, multi-extruder and hotend-as-extruder printers. The other interface rows also serve
        // the Edge interface options on every printer and stay.
        toggle_line("filament_tower_interface_purge_volume", TowerInterface::bambu_features_supported(cfg));

        // #1052 review S2: shown where they are used, the mirror of the process "Prime volume" grey-out
        // (WipeTower::bambu_prime_volume() on Bambu Lab printers). The hotend-change prime needs a hotend change on
        // one extruder: a rack that is not driven as separate extruders (H2C, not H3C).
        const auto *rack_counts = cfg.option<ConfigOptionInts>("extruder_max_nozzle_count");
        const auto *nozzles     = cfg.option<ConfigOptionFloats>("nozzle_diameter");
        const auto *as_extruder = cfg.option<ConfigOptionBool>("handle_hotend_as_extruder");
        const bool  rack        = rack_counts != nullptr &&
                          std::any_of(rack_counts->values.begin(), rack_counts->values.end(), [](int c) { return c > 1; });
        const bool  hotend_as_extruder = (as_extruder != nullptr && as_extruder->value) ||
                                        (rack && nozzles != nullptr && nozzles->values.size() == 1 && rack_counts->values.size() == 1);
        toggle_line("filament_prime_volume", is_BBL_printer);
        toggle_line("filament_prime_volume_nc", is_BBL_printer && rack && !hotend_as_extruder);
        toggle_option("filament_prime_volume", !prime_saving);
        toggle_option("filament_prime_volume_nc", !prime_saving);

        // Edge (U1 pre-cool design, D7): the precooling target and travel time after ramming are greyed, not hidden, where
        // the slicer does not read them (precool_field_use(): the printer's Enable pre-heating, Bambu Lab multi-nozzle or
        // rack, or another tool changer on the Type 2 tower).
        const PreCoolFieldUse precool = precool_field_use(cfg, is_BBL_printer);
        toggle_option("filament_pre_cooling_temperature", precool.extruder_change_target);
        toggle_option("filament_ramming_travel_time", precool.extruder_change_travel);
        toggle_option("filament_pre_cooling_temperature_nc", precool.hotend_change);
        toggle_option("filament_ramming_travel_time_nc", precool.hotend_change);
    }

    // Per-nozzle process P5: with a nozzle size selected, only the values that can differ per nozzle are editable.
    if (m_size_view && m_flow_variant_view &&
        std::any_of(m_flow_variant_view->pages.begin(), m_flow_variant_view->pages.end(),
                    [this](const PageShp& page) { return page.get() == m_active_page; })) {
        for (const ConfigOptionsGroupShp& group : m_active_page->m_optgroups)
            for (const auto& option : group->opt_map()) {
                const std::string& key = option.second.first;
                if (is_filament_nozzle_size_key(key))
                    continue;
                if (Field* field = m_active_page->get_field(key); field != nullptr) {
                    field->toggle(false);
                    m_size_locked.push_back(key);
                }
            }
        // The override switches write the preset's own values: not while a size is shown.
        for (auto& [key, checkbox] : m_overrides_options)
            if (checkbox != nullptr)
                checkbox->Enable(false);
    }
}

void TabFilament::update()
{
    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptSLA)
        return; // ys_FIXME

    m_config_manipulation.check_filament_max_volumetric_speed(m_config);

    m_update_cnt++;

    update_description_lines();
    update_price_note();
    update_makeup_note();
    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();

    toggle_options();

    m_update_cnt--;

    if (m_update_cnt == 0)
        wxGetApp().mainframe->on_config_changed(m_config);
}

void TabFilament::clear_pages()
{
    Tab::clear_pages();

    m_volumetric_speed_description_line = nullptr;
	m_cooling_description_line = nullptr;
    m_price_note = nullptr;
    m_makeup_note = nullptr;
    m_nozzle_values_note = nullptr; // P5
    m_size_locked.clear();
    m_gcode_sync_lines.clear(); // G-code sync PR 3

    //BBS: GUI refactor
    m_overrides_options.clear();
}

wxSizer* Tab::description_line_widget(wxWindow* parent, ogStaticText* *StaticText, wxString text /*= wxEmptyString*/)
{
    *StaticText = new ogStaticText(parent, text);

//	auto font = (new wxSystemSettings)->GetFont(wxSYS_DEFAULT_GUI_FONT);
    (*StaticText)->SetFont(wxGetApp().normal_font());

    auto sizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(*StaticText, 1, wxEXPAND|wxALL, 0);
    return sizer;
}

bool Tab::saved_preset_is_dirty() const { return m_presets->saved_is_dirty(); }
void Tab::update_saved_preset_from_current_preset() { m_presets->update_saved_preset_from_current_preset(); }
bool Tab::current_preset_is_dirty() const { return m_presets->current_is_dirty(); }

void TabPrinter::build()
{
    m_presets = &m_preset_bundle->printers;
    m_printer_technology = m_presets->get_selected_preset().printer_technology();

    // For DiffPresetDialog we use options list which is saved in Searcher class.
    // Options for the Searcher is added in the moment of pages creation.
    // So, build first of all printer pages for non-selected printer technology...
    //std::string def_preset_name = "- default " + std::string(m_printer_technology == ptSLA ? "FFF" : "SLA") + " -";
    std::string def_preset_name = "Default Printer";
    m_config = &m_presets->find_preset(def_preset_name)->config;
    m_printer_technology == ptSLA ? build_fff() : build_sla();
    if (m_printer_technology == ptSLA)
        m_extruders_count_old = 0;// revert this value

    // ... and than for selected printer technology
    load_initial_data();
    m_printer_technology == ptSLA ? build_sla() : build_fff();
}

// EdgeSlicer Bed leveling tool (bed_leveling_tool): "Auto", then "Tool 1".."Tool N" for the edited printer's N tools.
// The value is the entry's index: 0 = Auto, k = tool k. A value above N (the printer lost tools) shows no entry
// selected; slicing then warns and levels with the first tool.
struct DynamicToolList : DynamicList
{
    size_t tools = 1;

    void set_tools(size_t count)
    {
        tools = std::max<size_t>(count, 1);
        DynamicList::update();
    }
    void apply_on(Choice *c) override
    {
        auto cb = dynamic_cast<ComboBox *>(c->window);
        if (cb == nullptr)
            return;
        const int n = cb->GetSelection();
        cb->Clear();
        cb->Append(_L("Auto"));
        for (size_t i = 1; i <= tools; ++i)
            cb->Append(wxString::Format(_L("Tool %d"), int(i)));
        if (n >= 0 && n < int(cb->GetCount()))
            cb->SetSelection(n);
    }
    wxString get_value(int index) override
    {
        wxString str;
        str << std::max(index, 0);
        return str;
    }
    int index_of(wxString value) override
    {
        long n = 0;
        return (value.ToLong(&n) && n >= 0 && n <= long(tools)) ? int(n) : -1;
    }
};
static DynamicToolList s_bed_leveling_tool_list;

void TabPrinter::build_fff()
{
    if (!m_pages.empty())
        m_pages.resize(0);
    // to avoid redundant memory allocation / deallocation during extruders count changing
    m_pages.reserve(30);

    auto   *nozzle_diameter = dynamic_cast<const ConfigOptionFloats*>(m_config->option("nozzle_diameter"));
    m_initial_extruders_count = m_extruders_count = nozzle_diameter->values.size();
    s_bed_leveling_tool_list.tools = std::max<size_t>(m_extruders_count, 1);
    Choice::register_dynamic_list("bed_leveling_tool", &s_bed_leveling_tool_list);
    // BBS
    //wxGetApp().obj_list()->update_objects_list_filament_column(m_initial_extruders_count);

    const Preset* parent_preset = m_printer_technology == ptSLA ? nullptr // just for first build, if SLA printer preset is selected
                                  : m_presets->get_selected_preset_parent();
    m_sys_extruders_count = parent_preset == nullptr ? 0 :
            static_cast<const ConfigOptionFloats*>(parent_preset->config.option("nozzle_diameter"))->values.size();

    auto page = add_options_page(L("Basic information"), "custom-gcode_object-info"); // ORCA: icon only visible on placeholders
    auto optgroup = page->new_optgroup(L("Printable space"), "param_printable_space");

        create_line_with_widget(optgroup.get(), "printable_area", "custom-svg-and-png-bed-textures_124612", [this](wxWindow* parent) {
           return 	create_bed_shape_widget(parent);
        });
        Option option = optgroup->get_option("bed_exclude_area");
        option.opt.full_width = true;
        optgroup->append_single_option_line(option);
        // optgroup->append_single_option_line("printable_area");
        optgroup->append_single_option_line("printable_height");
        optgroup->append_single_option_line("support_multi_bed_types","bed-types");
        optgroup->append_single_option_line("nozzle_volume");
        optgroup->append_single_option_line("best_object_pos");
        optgroup->append_single_option_line("z_offset");
        optgroup->append_single_option_line("preferred_orientation");

        optgroup = page->new_optgroup(L("Advanced"), L"param_advanced");
        optgroup->append_single_option_line("printer_structure");
        optgroup->append_single_option_line("gcode_flavor");
        optgroup->append_single_option_line("gcode_skip_config_block");
        optgroup->append_single_option_line("pellet_modded_printer", "pellet-flow-coefficient");
        optgroup->append_single_option_line("bbl_use_printhost");
        optgroup->append_single_option_line("enable_power_loss_recovery"); // Orca #11582
        optgroup->append_single_option_line("disable_m73");
        optgroup->append_single_option_line("bed_leveling_tool");
        option = optgroup->get_option("thumbnails");
        option.opt.full_width = true;
        optgroup->append_single_option_line(option);
        // optgroup->append_single_option_line("thumbnails_format");
        optgroup->m_on_change = [this](t_config_option_key opt_key, boost::any value) {
            wxTheApp->CallAfter([this, opt_key, value]() {
                if (opt_key == "thumbnails" && m_config->has("thumbnails_format")) {
                    // to backward compatibility we need to update "thumbnails_format" from new "thumbnails"
                    const std::string val = boost::any_cast<std::string>(value);
                    if (!value.empty()) {
                        auto [thumbnails_list, errors] = GCodeThumbnails::make_and_check_thumbnail_list(val);

                        if (errors != enum_bitmask<ThumbnailError>()) {
                            // TRN: The first argument is the parameter's name; the second argument is its value.
                            std::string error_str = format(_u8L("Invalid value provided for parameter %1%: %2%"), "thumbnails", val);
                            error_str += GCodeThumbnails::get_error_string(errors);
                            InfoDialog(parent(), _L("G-code flavor is switched"), from_u8(error_str)).ShowModal();
                        }

                        if (!thumbnails_list.empty()) {
                            GCodeThumbnailsFormat old_format = GCodeThumbnailsFormat(m_config->option("thumbnails_format")->getInt());
                            GCodeThumbnailsFormat new_format = thumbnails_list.begin()->first;
                            if (old_format != new_format) {
                                DynamicPrintConfig new_conf = *m_config;

                                auto* opt = m_config->option("thumbnails_format")->clone();
                                opt->setInt(int(new_format));
                                new_conf.set_key_value("thumbnails_format", opt);

                                load_config(new_conf);
                            }
                        }
                    }
                }

                update_dirty();
                on_value_change(opt_key, value);
            });
        };

        optgroup->append_single_option_line("use_relative_e_distances");
        optgroup->append_single_option_line("use_firmware_retraction");
        // optgroup->append_single_option_line("spaghetti_detector");
        optgroup->append_single_option_line("time_cost");
        {
            // Your own machine rate (Costs window) shadows this preset's Time cost when set: say so here.
            Line rate_note_line = Line{ "", "" };
            rate_note_line.full_width = 1;
            rate_note_line.widget = [this](wxWindow* parent) { return rate_note_create_widget(parent); };
            optgroup->append_line(rate_note_line);
        }

        optgroup  = page->new_optgroup(L("Cooling Fan"), "param_cooling_fan");
        Line line = Line{ L("Fan speed-up time"), optgroup->get_option("fan_speedup_time").opt.tooltip };
        line.append_option(optgroup->get_option("fan_speedup_time"));
        line.append_option(optgroup->get_option("fan_speedup_overhangs"));
        optgroup->append_line(line);
        optgroup->append_single_option_line("fan_kickstart");
        // ORCA: minimum non-zero part cooling fan speed.
        optgroup->append_single_option_line("part_cooling_fan_min_pwm");

        optgroup = page->new_optgroup(L("Extruder Clearance"), "param_extruder_clearence");
        optgroup->append_single_option_line("extruder_clearance_radius");
        optgroup->append_single_option_line("extruder_clearance_max_radius");
        optgroup->append_single_option_line("extruder_clearance_dist_to_rod");
        optgroup->append_single_option_line("extruder_clearance_height_to_rod");
        optgroup->append_single_option_line("extruder_clearance_height_to_lid");

        // EdgeSlicer, curved tops on any printer (tests/design_curved_tops_any_printer.md, 5.1): the print head values the
        // curved-tops planner and the head contact check need on a printer EdgeSlicer has no checked head data for.
        optgroup = page->new_optgroup(L("Head clearance"), "param_extruder_clearence");
        optgroup->append_single_option_line("head_nozzle_protrusion");
        optgroup->append_single_option_line("head_max_surface_angle");
        optgroup->append_single_option_line("head_nozzle_contact_record");

        optgroup = page->new_optgroup(L("Adaptive bed mesh"), "param_adaptive_mesh");
        optgroup->append_single_option_line("bed_mesh_min", "adaptive-bed-mesh");
        optgroup->append_single_option_line("bed_mesh_max", "adaptive-bed-mesh");
        optgroup->append_single_option_line("bed_mesh_probe_distance", "adaptive-bed-mesh");
        optgroup->append_single_option_line("adaptive_bed_mesh_margin", "adaptive-bed-mesh");

        optgroup = page->new_optgroup(L("Accessory"), "param_accessory");
        optgroup->append_single_option_line("nozzle_type");
        optgroup->append_single_option_line("nozzle_hrc");
        optgroup->append_single_option_line("auxiliary_fan", "auxiliary-fan");
        optgroup->append_single_option_line("support_chamber_temp_control", "chamber-temperature");
        optgroup->append_single_option_line("support_air_filtration", "air-filtration");
        optgroup->append_single_option_line("cooling_filter_enabled");

        // Only a Snapmaker tool changer can do this; toggle_options() hides the whole line for
        // every other printer, so nobody is offered a switch their machine will ignore.
        optgroup = page->new_optgroup(L("End of print"), "param_gcode");
        optgroup->append_single_option_line("unload_filaments_at_end");

        auto edit_custom_gcode_fn = [this](const t_config_option_key& opt_key) { edit_custom_gcode(opt_key); };

    const int gcode_field_height = 15; // 150
    const int notes_field_height = 25; // 250
    page = add_options_page(L("Machine G-code"), "custom-gcode_gcode"); // ORCA: icon only visible on placeholders
        // Under each field (add_gcode_sync_line): how a copied printer's G-code compares with its system printer's.
        optgroup = page->new_optgroup(L("File header G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        {
            // PR 3 of the G-code sync: a printer not linked to a system printer gets "Link to system printer" here.
            Line link_line = Line{ "", "" };
            link_line.full_width = 1;
            link_line.widget = [this](wxWindow* parent) { return gcode_link_create_widget(parent); };
            optgroup->append_line(link_line);
        }
        option = optgroup->get_option("file_start_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = 8;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "file_start_gcode");

        optgroup = page->new_optgroup(L("Machine start G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
            update_sound_widgets();
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("machine_start_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "machine_start_gcode");
        {
            // Startup sound (tests/design_startup_sounds.md): a MIDI file -> the M1006 tune above.
            Line startup_sound_line = Line{ "", "" };
            startup_sound_line.full_width = 1;
            startup_sound_line.widget = [this](wxWindow* parent) { return sound_create_widget(parent, false); };
            optgroup->append_line(startup_sound_line);
        }

        optgroup = page->new_optgroup(L("Machine end G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
            update_sound_widgets();
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("machine_end_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "machine_end_gcode");
        {
            // Ending sound: the same, for the M1006 tune in the end G-code above.
            Line ending_sound_line = Line{ "", "" };
            ending_sound_line.full_width = 1;
            ending_sound_line.widget = [this](wxWindow* parent) { return sound_create_widget(parent, true); };
            optgroup->append_line(ending_sound_line);
        }

        optgroup              = page->new_optgroup(L("Printing by object G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, optgroup](const t_config_option_key &opt_key, const boost::any &value) {
            validate_custom_gcode_cb(this, optgroup, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option                = optgroup->get_option("printing_by_object_gcode");
        option.opt.full_width = true;
        option.opt.is_code    = true;
        option.opt.height     = gcode_field_height; // 150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "printing_by_object_gcode");


        optgroup = page->new_optgroup(L("Before layer change G-code"),"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("before_layer_change_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "before_layer_change_gcode");

        optgroup = page->new_optgroup(L("Layer change G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("layer_change_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "layer_change_gcode");

        optgroup = page->new_optgroup(L("Timelapse G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("time_lapse_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "time_lapse_gcode");

        optgroup = page->new_optgroup(L("Change filament G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("change_filament_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "change_filament_gcode");

        optgroup = page->new_optgroup(L("Change extrusion role G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key &opt_key, const boost::any &value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("change_extrusion_role_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "change_extrusion_role_gcode");

        optgroup = page->new_optgroup(L("Pause G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("machine_pause_gcode");
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "machine_pause_gcode");

        optgroup = page->new_optgroup(L("Template Custom G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("template_custom_gcode");
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);
        add_gcode_sync_line(optgroup, "template_custom_gcode");

    page = add_options_page(L("Notes"), "custom-gcode_note"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Notes"), "note", 0);
        option = optgroup->get_option("printer_notes");
        option.opt.full_width = true;
        option.opt.height = notes_field_height;//250;
        optgroup->append_single_option_line(option);
#if 0
    //page = add_options_page(L("Dependencies"), "advanced");
    //    optgroup = page->new_optgroup(L("Profile dependencies"));

    //    build_preset_description_line(optgroup.get());
#endif
    build_unregular_pages(true);
}

void TabPrinter::build_sla()
{
    //if (!m_pages.empty())
    //    m_pages.resize(0);
    //auto page = add_options_page(L("General"), "printer");
    //auto optgroup = page->new_optgroup(L("Size and coordinates"));

    //create_line_with_widget(optgroup.get(), "printable_area", "custom-svg-and-png-bed-textures_124612", [this](wxWindow* parent) {
    //    return 	create_bed_shape_widget(parent);
    //});
    //optgroup->append_single_option_line("printable_height");

    //optgroup = page->new_optgroup(L("Display"));
    //optgroup->append_single_option_line("display_width");
    //optgroup->append_single_option_line("display_height");

    //auto option = optgroup->get_option("display_pixels_x");
    //Line line = { option.opt.full_label, "" };
    //line.append_option(option);
    //line.append_option(optgroup->get_option("display_pixels_y"));
    //optgroup->append_line(line);
    //optgroup->append_single_option_line("display_orientation");

    //// FIXME: This should be on one line in the UI
    //optgroup->append_single_option_line("display_mirror_x");
    //optgroup->append_single_option_line("display_mirror_y");

    //optgroup = page->new_optgroup(L("Tilt"));
    //line = { L("Tilt time"), "" };
    //line.append_option(optgroup->get_option("fast_tilt_time"));
    //line.append_option(optgroup->get_option("slow_tilt_time"));
    //optgroup->append_line(line);
    //optgroup->append_single_option_line("area_fill");

    //optgroup = page->new_optgroup(L("Corrections"));
    //line = Line{ m_config->def()->get("relative_correction")->full_label, "" };
    //for (auto& axis : { "X", "Y", "Z" }) {
    //    auto opt = optgroup->get_option(std::string("relative_correction_") + char(std::tolower(axis[0])));
    //    opt.opt.label = axis;
    //    line.append_option(opt);
    //}
    //optgroup->append_line(line);
    //optgroup->append_single_option_line("absolute_correction");
    //optgroup->append_single_option_line("elefant_foot_compensation");
    //optgroup->append_single_option_line("elefant_foot_min_width");
    //optgroup->append_single_option_line("gamma_correction");
    //
    //optgroup = page->new_optgroup(L("Exposure"));
    //optgroup->append_single_option_line("min_exposure_time");
    //optgroup->append_single_option_line("max_exposure_time");
    //optgroup->append_single_option_line("min_initial_exposure_time");
    //optgroup->append_single_option_line("max_initial_exposure_time");

    //page = add_options_page(L("Dependencies"), "wrench.png");
    //optgroup = page->new_optgroup(L("Profile dependencies"));

    //build_preset_description_line(optgroup.get());
}

void TabPrinter::extruders_count_changed(size_t extruders_count)
{
    bool is_count_changed = false;
    if (m_extruders_count != extruders_count) {
        m_extruders_count = extruders_count;
        m_preset_bundle->printers.get_edited_preset().set_num_extruders(extruders_count);
        m_preset_bundle->update_multi_material_filament_presets();
        is_count_changed = true;
    }
    // Orca: support multi tool
    else if (m_extruders_count == 1 &&
             m_preset_bundle->project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values.size()>1)
        m_preset_bundle->update_multi_material_filament_presets();

    /* This function should be call in any case because of correct updating/rebuilding
     * of unregular pages of a Printer Settings
     */
    build_unregular_pages();
    // EdgeSlicer Bed leveling tool: offer the printer's tools.
    s_bed_leveling_tool_list.set_tools(m_extruders_count);

    if (is_count_changed) {
        on_value_change("extruders_count", extruders_count);
        // BBS
        //wxGetApp().obj_list()->update_objects_list_filament_column(extruders_count);
    }
}

void TabPrinter::append_option_line(ConfigOptionsGroupShp optgroup, const std::string opt_key)
{
    auto option = optgroup->get_option(opt_key, 0);
    auto line = Line{ option.opt.full_label, "" };
    line.append_option(option);
    if (m_use_silent_mode
        || m_printer_technology == ptSLA // just for first build, if SLA printer preset is selected
        )
        line.append_option(optgroup->get_option(opt_key, 1));
    optgroup->append_line(line);
}

PageShp TabPrinter::build_kinematics_page()
{
    auto page = add_options_page(L("Motion ability"), "custom-gcode_motion", true); // ORCA: icon only visible on placeholders

    if (m_use_silent_mode) {
        // Legend for OptionsGroups
        auto optgroup = page->new_optgroup("");
        auto line = Line{ "", "" };

        ConfigOptionDef def;
        def.type = coString;
        def.width = Field::def_width();
        def.gui_type = ConfigOptionDef::GUIType::legend;
        def.mode = comDevelop;
        //def.tooltip = L("Values in this column are for Normal mode");
        def.set_default_value(new ConfigOptionString{ _(L("Normal")).ToUTF8().data() });

        auto option = Option(def, "full_power_legend");
        line.append_option(option);

        //def.tooltip = L("Values in this column are for Stealth mode");
        def.set_default_value(new ConfigOptionString{ _(L("Silent")).ToUTF8().data() });
        option = Option(def, "silent_legend");
        line.append_option(option);

        optgroup->append_line(line);
    }
    auto optgroup = page->new_optgroup(L("Advanced"), "param_advanced");
    optgroup->append_single_option_line("emit_machine_limits_to_gcode");

    // resonance avoidance ported over from qidi slicer
    optgroup = page->new_optgroup(L("Resonance Compensation"), "param_resonance_avoidance");
    optgroup->append_single_option_line("resonance_avoidance");
    // Resonance‑avoidance speed inputs
    {
        Line resonance_line = {L("Resonance Avoidance Speed"), L""};
        resonance_line.append_option(optgroup->get_option("min_resonance_avoidance_speed"));
        resonance_line.append_option(optgroup->get_option("max_resonance_avoidance_speed"));
        optgroup->append_line(resonance_line);
    }
    optgroup->append_single_option_line("input_shaping_emit", "input-shaping-calib");
    optgroup->append_single_option_line("input_shaping_type", "input-shaping-calib");
    {
        Line freq_line = {L("Frequency"), L("The frequency of the anti-vibration signal will correspond to the natural frequency of the frame.")};
        freq_line.append_option(optgroup->get_option("input_shaping_freq_x"));
        freq_line.append_option(optgroup->get_option("input_shaping_freq_y"));
        optgroup->append_line(freq_line);
    }
    {
        Line damping_line = {L("Damping"), L("Damping ratio for the input shaping filter.")};
        damping_line.append_option(optgroup->get_option("input_shaping_damp_x"));
        damping_line.append_option(optgroup->get_option("input_shaping_damp_y"));
        optgroup->append_line(damping_line);
    }

    const std::vector<std::string> speed_axes{
        "machine_max_speed_x",
        "machine_max_speed_y",
        "machine_max_speed_z",
        "machine_max_speed_e"
    };
    optgroup = page->new_optgroup(L("Speed limitation"), "param_speed");
        for (const std::string &speed_axis : speed_axes)	{
            append_option_line(optgroup, speed_axis);
        }

    const std::vector<std::string> axes{ "x", "y", "z", "e" };
        optgroup = page->new_optgroup(L("Acceleration limitation"), "param_acceleration");
        for (const std::string &axis : axes)	{
            append_option_line(optgroup, "machine_max_acceleration_" + axis);
        }
        append_option_line(optgroup, "machine_max_acceleration_extruding");
        append_option_line(optgroup, "machine_max_acceleration_retracting");
        append_option_line(optgroup, "machine_max_acceleration_travel");

        optgroup = page->new_optgroup(L("Jerk limitation"), "param_jerk");
        // machine max junction deviation
        append_option_line(optgroup, "machine_max_junction_deviation");
        for (const std::string &axis : axes)	{
            append_option_line(optgroup, "machine_max_jerk_" + axis);
        }

    //optgroup = page->new_optgroup(L("Minimum feedrates"));
    //    append_option_line(optgroup, "machine_min_extruding_rate");
    //    append_option_line(optgroup, "machine_min_travel_rate");

    return page;
}

/* Previous name build_extruder_pages().
 *
 * This function was renamed because of now it implements not just an extruder pages building,
 * but "Motion ability" and "Single extruder MM setup" too
 * (These pages can changes according to the another values of a current preset)
 * */
void TabPrinter::build_unregular_pages(bool from_initial_build/* = false*/)
{
    size_t		n_before_extruders = 2;			//	Count of pages before Extruder pages
    auto        flavor = m_config->option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")->value;
    bool		is_marlin_flavor = (flavor == gcfMarlinLegacy || flavor == gcfMarlinFirmware || flavor == gcfKlipper || flavor == gcfRepRapFirmware || flavor == gcfRepetier);

    /* ! Freeze/Thaw in this function is needed to avoid call OnPaint() for erased pages
     * and be cause of application crash, when try to change Preset in moment,
     * when one of unregular pages is selected.
     *  */
    Freeze();

    // Add/delete Kinematics page according to is_marlin_flavor
    size_t existed_page = 0;
    for (size_t i = n_before_extruders; i < m_pages.size(); ++i) // first make sure it's not there already
        if (m_pages[i]->title().find(L("Motion ability")) != std::string::npos) {
            if (m_rebuild_kinematics_page)
                m_pages.erase(m_pages.begin() + i);
            else
                existed_page = i;
            break;
        }

    if (existed_page < n_before_extruders && (is_marlin_flavor || from_initial_build)) {
        auto page = build_kinematics_page();
        if (from_initial_build && !is_marlin_flavor)
            page->clear();
        else {
            m_pages.insert(m_pages.begin() + n_before_extruders, page);

            if (!machine_flow_variant_options().empty())
                register_flow_variant_view(
                    ConfigFlowDomain::Printer,
                    page,
                    []() -> const std::vector<std::string>& { return machine_flow_variant_options(); },
                    [](const std::string& key) { return is_machine_flow_variant_option(key); });
        }
    }

if (is_marlin_flavor)
    n_before_extruders++;
    size_t		n_after_single_extruder_MM = 2; //	Count of pages after single_extruder_multi_material page

    if (from_initial_build) {
        // create a page, but pretend it's an extruder page, so we can add it to m_pages ourselves
        auto page     = add_options_page(L("Multimaterial"), "custom-gcode_multi_material", true); // ORCA: icon only visible on placeholders
        auto optgroup = page->new_optgroup(L("Single extruder multi-material setup"), "param_multi_material");
        optgroup->append_single_option_line("single_extruder_multi_material", "semm");
        ConfigOptionDef def;
        def.type    = coInt, def.set_default_value(new ConfigOptionInt((int) m_extruders_count));
        def.label   = L("Extruders");
        def.tooltip = L("Number of extruders of the printer.");
        def.min     = 1;
        def.max     = MAXIMUM_EXTRUDER_NUMBER;
        def.mode    = comAdvanced;
        Option option(def, "extruders_count");
        optgroup->append_single_option_line(option);

        // Orca: rebuild missed extruder pages
        optgroup->m_on_change = [this, optgroup_wk = ConfigOptionsGroupWkp(optgroup)](t_config_option_key opt_key, boost::any value) {
            auto optgroup_sh = optgroup_wk.lock();
            if (!optgroup_sh)
                return;

            // optgroup->get_value() return int for def.type == coInt,
            // Thus, there should be boost::any_cast<int> !
            // Otherwise, boost::any_cast<size_t> causes an "unhandled unknown exception"
            const auto v = optgroup_sh->get_value("extruders_count");
            if (v.empty()) return;
            size_t extruders_count = static_cast<size_t>(boost::any_cast<int>(v));
            wxTheApp->CallAfter([this, opt_key, value, extruders_count]() {
                if (opt_key == "extruders_count" || opt_key == "single_extruder_multi_material") {
                    extruders_count_changed(extruders_count);
                    init_options_list(); // m_options_list should be updated before UI updating
                    update_dirty();
                    if (opt_key == "single_extruder_multi_material") { // the single_extruder_multimaterial was added to force pages
                        on_value_change(opt_key, value);                      // rebuild - let's make sure the on_value_change is not skipped

                        if (boost::any_cast<bool>(value) && m_extruders_count > 1) {
                            SuppressBackgroundProcessingUpdate sbpu;

// Orca: we use a different logic here. If SEMM is enabled, we set extruder count to 1.
#if 1
                            extruders_count_changed(1);
#else

                            std::vector<double> nozzle_diameters =
                                static_cast<const ConfigOptionFloats*>(m_config->option("nozzle_diameter"))->values;
                            const double frst_diam = nozzle_diameters[0];

                            for (auto cur_diam : nozzle_diameters) {
                                // if value is differs from first nozzle diameter value
                                if (fabs(cur_diam - frst_diam) > EPSILON) {
                                    const wxString msg_text = _(
                                        L("Single Extruder Multi Material is selected, \n"
                                          "and all extruders must have the same diameter.\n"
                                          "Do you want to change the diameter for all extruders to first extruder nozzle diameter value?"));
                                    MessageDialog dialog(parent(), msg_text, _(L("Nozzle diameter")), wxICON_WARNING | wxYES_NO);

                                    DynamicPrintConfig new_conf = *m_config;
                                    if (dialog.ShowModal() == wxID_YES) {
                                        for (size_t i = 1; i < nozzle_diameters.size(); i++)
                                            nozzle_diameters[i] = frst_diam;

                                        new_conf.set_key_value("nozzle_diameter", new ConfigOptionFloats(nozzle_diameters));
                                    } else
                                        new_conf.set_key_value("single_extruder_multi_material", new ConfigOptionBool(false));

                                    load_config(new_conf);
                                    break;
                                }
                            }
#endif
                        }

                        m_preset_bundle->update_compatible(PresetSelectCompatibleType::Never);
                        // Upadte related comboboxes on Sidebar and Tabs
                        Sidebar& sidebar = wxGetApp().plater()->sidebar();
                        for (const Preset::Type& type : {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT}) {
                            sidebar.update_presets(type);
                            wxGetApp().get_tab(type)->update_tab_ui();
                        }
                    }
                }
                else {
                    update_dirty();
                    on_value_change(opt_key, value);
                }
            });
        };
        optgroup->append_single_option_line("manual_filament_change", "semm#manual-filament-change");
        // U1 multiACE (docs/wiki/U1-multiACE.md): shown for a printer with virtual tools only.
        optgroup->append_single_option_line("multiace_purge_from_flush_volumes");

        optgroup = page->new_optgroup(L("Wipe tower"), "param_tower");
        optgroup->append_single_option_line("wipe_tower_type", "semm#wipe-tower-type");
        optgroup->append_single_option_line("purge_in_prime_tower", "semm");
        optgroup->append_single_option_line("enable_filament_ramming", "semm");
        optgroup->append_single_option_line("tool_change_on_wipe_tower", "semm");
        optgroup->append_single_option_line("wait_for_temp_on_wipe_tower", "semm");
        optgroup->append_single_option_line("toolchange_prime_in_model");
        optgroup->append_single_option_line("ramming_line_width_ratio");
        optgroup->append_single_option_line("enable_change_pressure_when_wiping");
        optgroup->append_single_option_line("ramming_pressure_advance_value");

         // 添加依赖关系处理
        optgroup->m_on_change = [this, optgroup](t_config_option_key opt_key, boost::any value) {
            if (opt_key == "enable_change_pressure_when_wiping") {
                bool enable_pressure = boost::any_cast<bool>(value);
                // 根据enable_change_pressure_when_wiping的值来启用/禁用ramming_pressure_advance_value
                optgroup->enable_field("ramming_pressure_advance_value", enable_pressure);
            }
            
            // 调用原有的更新逻辑
            update_dirty();
            on_value_change(opt_key, value);
        };


        // Per-nozzle process P5: the per-tool process slots and the physical-nozzle declaration (P4 keys).
        optgroup = page->new_optgroup(L("Per-nozzle settings (experimental)"), "param_settings");
        optgroup->append_single_option_line("tool_slot_model");
        optgroup->append_single_option_line("support_filament_nozzle_mapping");

        optgroup = page->new_optgroup(L("Single extruder multi-material parameters"), "param_settings");
        optgroup->append_single_option_line("cooling_tube_retraction", "semm");
        optgroup->append_single_option_line("cooling_tube_length", "semm");
        optgroup->append_single_option_line("parking_pos_retraction", "semm");
        optgroup->append_single_option_line("extra_loading_move", "semm");
        optgroup->append_single_option_line("high_current_on_filament_swap", "semm");

        optgroup = page->new_optgroup(L("Advanced"), L"param_advanced");
        optgroup->append_single_option_line("machine_prepare_time");
        optgroup->append_single_option_line("machine_load_filament_time");
        optgroup->append_single_option_line("machine_unload_filament_time");
        optgroup->append_single_option_line("machine_tool_change_time");
        optgroup->append_single_option_line("tool_change_temprature_wait");
        // Edge (U1 pre-cool design, D2): Bambu multi-nozzle pre-cooling / pre-heating, and on other tool changers the
        // prime tower pre-cool of the outgoing tool. The filament Multimaterial page greys its fields by this switch.
        optgroup->append_single_option_line("enable_pre_heating");
        // Edge (tower cool phase 3, D2/D3): how long the outgoing tool cools on the tower. hotend_cooling_rate shows its
        // first value, which the tower reads for every tool unless the profile lists one per tool or extruder variant
        // (Bambu Lab printers keep one per extruder variant: hidden there).
        optgroup->append_single_option_line("hotend_cooling_rate", "", 0);
        // Edge (consistent layer time PR 8, design 7): the reheat of the nozzle temperature dip; first value, as above.
        optgroup->append_single_option_line("hotend_heating_rate", "", 0);
        optgroup->append_single_option_line("tower_precool_max_time");

        m_pages.insert(m_pages.end() - n_after_single_extruder_MM, page);
    }

    // The extruder pages bind each per-variant retraction field to the slot the slicer reads for that
    // extruder. When those slots move (a preset in the per-extruder-variant layout, another nozzle flow
    // type), the pages are built again.
    m_variant_sources = extruder_variant_sources();
    if (std::vector<size_t> layout = extruder_field_layout(); layout != m_extruder_field_layout) {
        if (m_extruders_count_old > 0) {
            const auto first = m_pages.begin() + n_before_extruders;
            const auto last  = first + m_extruders_count_old;
            if (std::any_of(first, last, [this](const PageShp &page) { return page.get() == m_active_page; })) {
                clear_pages();
                m_active_page = nullptr;
            }
            m_pages.erase(first, last);
            m_extruders_count_old = 0;
        }
        m_extruder_field_layout = std::move(layout);
    }

    // Orca: build missed extruder pages
    for (auto extruder_idx = m_extruders_count_old; extruder_idx < m_extruders_count; ++extruder_idx) {
        // auto extruder_idx = 0;
        const wxString& page_name = wxString::Format(_L("Extruder %d"), int(extruder_idx + 1));
        bool page_exist = false;
        for (auto page_temp : m_pages) {
            if (page_temp->title() == page_name) {
                page_exist = true;
                break;
            }
        }

        if (!page_exist)
        {
            //# build page
            //const wxString& page_name = wxString::Format(_L("Extruder %d"), int(extruder_idx + 1));
            auto page = add_options_page(page_name, "custom-gcode_extruder", true); // ORCA: icon only visible on placeholders
            page->view_key = extruder_page_view_key;
            m_pages.insert(m_pages.begin() + n_before_extruders + extruder_idx, page);

                auto optgroup = page->new_optgroup(L("Size"), L"param_extruder_size");
                optgroup->append_single_option_line("nozzle_diameter", "", extruder_idx);
                // Nozzle strip (tests/design_bambu29_mixed_nozzle_compare.md 4.3): the nozzles this project gives the extruders
                // (P7's size, P9's rack slots, the flow type) are set in the Extruder Settings dialog, which replaces the per-page
                // size picker and the rack text box. The printer preset's own values on this page are not changed by it.
                {
                    Line size_line = Line{ _L("Nozzles in this project"),
                                           _L("The nozzle size and type each extruder carries in the current project, and the nozzles in "
                                              "a nozzle rack. The printer preset is not changed. Saved with the project and remembered for "
                                              "this printer model. Also in the Prepare sidebar's nozzle strip, or synced from a connected "
                                              "printer.") };
                    size_line.widget = [this](wxWindow* parent) {
                        auto* sizer  = new wxBoxSizer(wxHORIZONTAL);
                        auto* button = new Button(parent, _L("Extruder settings") + dots);
                        button->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);
                        button->Bind(wxEVT_BUTTON, [](wxCommandEvent&) {
                            // After the click: applying the dialog refreshes this page.
                            wxGetApp().CallAfter([]() {
                                if (wxGetApp().plater() != nullptr)
                                    wxGetApp().plater()->sidebar().show_extruder_settings_dialog();
                            });
                        });
                        sizer->Add(button, 0, wxALIGN_CENTER_VERTICAL);
                        return sizer;
                    };
                    optgroup->append_line(size_line);
                }

                optgroup->m_on_change = [this, extruder_idx](const t_config_option_key& opt_key, boost::any value)
                {
                    // Mixed nozzle sizes (Phase 3): changing extruder N's diameter changes only
                    // extruder N on a machine that can carry different nozzles at the same time (a
                    // toolchanger such as the Snapmaker U1, or a dual-extruder H2D / H2C / X2D).
                    // On such a machine we OFFER to apply the value to every extruder and default
                    // to leaving the others alone. On a single-extruder multi-material printer
                    // every filament goes through the SAME physical nozzle, so a per-extruder
                    // diameter is meaningless and the old forced sync is kept unchanged.
                    // Per-nozzle process P9 (the owner's P8 bug: Extruder 2/3/4 jumped back to Extruder 1). The chain below
                    // rebuilds the page list: update_dirty() -> on_presets_changed() -> Sidebar::update_presets(TYPE_PRINTER)
                    // -> TabPrinter::on_preset_loaded() -> extruders_count_changed() -> build_unregular_pages() ->
                    // rebuild_page_tree() (the printer preset is "refreshed", not reselected). P8 queued its fix with
                    // CallAfter BEFORE the "Only Extruder N / Apply to all" dialog, whose modal loop ran it at once, before
                    // the rebuild. Now the page is held for the whole handler (every rebuild lands on it) and released after it.
                    const bool diameter_change = opt_key.find("nozzle_diameter") != std::string::npos;
                    if (diameter_change)
                        hold_page(wxString::Format(_L("Extruder %d"), int(extruder_idx + 1)));
                    if (m_extruders_count > 1 && opt_key.find("nozzle_diameter") != std::string::npos)
                    {
                        SuppressBackgroundProcessingUpdate sbpu;
                        const bool          is_SEMM = m_config->opt_bool("single_extruder_multi_material");
                        const double        new_nd  = boost::any_cast<double>(value);
                        std::vector<double> nozzle_diameters = static_cast<const ConfigOptionFloats*>(m_config->option("nozzle_diameter"))->values;

                        // Does any other extruder still differ from the value just entered?
                        bool others_differ = false;
                        for (size_t i = 0; i < nozzle_diameters.size(); ++i)
                            if (i != extruder_idx && fabs(nozzle_diameters[i] - new_nd) > EPSILON)
                                others_differ = true;

                        if (others_differ) {
                            bool apply_to_all = false;
                            bool revert       = false;
                            if (is_SEMM) {
                                // Unchanged behaviour for SEMM: one physical nozzle, so every value
                                // must agree. Yes = adopt the new value everywhere, No = revert.
                                const wxString msg_text = _L("This is a single extruder multi-material printer, diameters of all extruders "
                                                             "will be set to the new value. Do you want to proceed?");
                                MessageDialog dialog(parent(), msg_text, _L("Nozzle diameter"), wxICON_WARNING | wxYES_NO);
                                if (dialog.ShowModal() == wxID_YES)
                                    apply_to_all = true;
                                else
                                    revert = true;
                            } else {
                                // Mixed diameters are supported here: an offer, not a forced action.
                                // Note the button roles are deliberately inverted with respect to
                                // the SEMM branch - YES is "only this extruder". MessageDialog
                                // auto-answers YES when a phone/agent request drives the GUI
                                // (MsgDialog.cpp), so YES must be the harmless answer that keeps
                                // the per-extruder value the user just typed.
                                const wxString diameter_str = from_u8(format_diameter_to_str(new_nd));
                                const wxString msg_text     = wxString::Format(
                                    _L("This printer's extruders can carry nozzles of different diameters, so this change "
                                       "applies to Extruder %d only.\n\nApply %s mm to every extruder instead?"),
                                    int(extruder_idx + 1), diameter_str);
                                MessageDialog dialog(parent(), msg_text, _L("Nozzle diameter"),
                                                     wxICON_INFORMATION | wxYES_NO | wxCANCEL);
                                dialog.SetButtonLabel(wxID_YES, wxString::Format(_L("Only Extruder %d"), int(extruder_idx + 1)), true);
                                dialog.SetButtonLabel(wxID_NO, wxString::Format(_L("Apply %s mm to all extruders"), diameter_str));
                                dialog.SetButtonLabel(wxID_CANCEL, _L("Cancel"));
                                const int res = dialog.ShowModal();
                                if (res == wxID_NO)
                                    apply_to_all = true;
                                else if (res == wxID_CANCEL)
                                    revert = true;
                                // wxID_YES (the focused default): keep the per-extruder value,
                                // write nothing.
                            }

                            if (apply_to_all || revert) {
                                if (apply_to_all) {
                                    for (size_t i = 0; i < nozzle_diameters.size(); i++) {
                                        if (i == extruder_idx)
                                            continue;
                                        nozzle_diameters[i] = new_nd;
                                    }
                                } else {
                                    // Put back what this extruder had before the edit.
                                    const auto *saved = static_cast<const ConfigOptionFloats *>(
                                        m_presets->get_edited_preset().config.option("nozzle_diameter"));
                                    if (saved != nullptr && extruder_idx < saved->values.size())
                                        nozzle_diameters[extruder_idx] = saved->values[extruder_idx];
                                }
                                DynamicPrintConfig new_conf = *m_config;
                                new_conf.set_key_value("nozzle_diameter", new ConfigOptionFloats(nozzle_diameters));
                                load_config(new_conf);
                            }
                        }
                    }

                    update_dirty();
                    update();
                    if (opt_key.find("nozzle_diameter") != std::string::npos) {
                        validate_filament_hot_bed_nozzle_relation(parent());
                        // The sidebar's nozzle summary and the per-slot filament lists both read
                        // nozzle_diameter, so refresh them as soon as one extruder changes.
                        if (wxGetApp().plater() != nullptr) {
                            wxGetApp().plater()->sidebar().update_nozzle_settings(false);
                            wxGetApp().plater()->sidebar().update_presets(Preset::TYPE_FILAMENT);
                        }
                    }
                    // P9: back on this extruder's page now, and once more after the queued refreshes.
                    if (diameter_change)
                        release_page();
                };

                // Per-nozzle process P5: the H2C's rack nozzle sizes (extruder_rack_nozzle_diameter, one text per extruder),
                // with what is wrong with the text right under it. Its own text box, not a config field: the key starts
                // empty (no entry per extruder), which a per-extruder field cannot write into.
                optgroup = page->new_optgroup(L("Nozzle rack (experimental)"), L"param_extruder_size");
                {
                    Line rack_line = Line{ _L("Rack nozzle diameters"),
                                           _L("Printers with a nozzle rack (H2C) only. The diameter of each nozzle in this extruder's rack, "
                                              "separated by commas, optionally with its flow type after a colon, e.g. 0.4, 0.4, 0.2, "
                                              "0.6:high_flow. The extruder's own nozzle size must be one of them. Empty when every rack "
                                              "nozzle has the extruder's nozzle diameter.") };
                    rack_line.widget = [this, extruder_idx](wxWindow* parent) {
                        const int em    = em_unit(parent);
                        auto*     sizer = new wxBoxSizer(wxVERTICAL);
                        auto*     edit  = new wxTextCtrl(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(em * 20, -1),
                                                         wxTE_PROCESS_ENTER);
                        auto*     label = new wxStaticText(parent, wxID_ANY, wxEmptyString);
                        label->SetForegroundColour(wxColour("#E14747"));
                        label->Hide();
                        sizer->Add(edit, 0);
                        sizer->Add(label, 0, wxTOP, em / 4);
                        // P9 (owner crash report 2026-11-02): the text is read when the box is left and stored after the event,
                        // never inside the focus change: storing it refreshes the printer pages, which can destroy this box.
                        auto commit = [this, extruder_idx](const std::string& text) {
                            if (m_config == nullptr)
                                return;
                            std::vector<std::string> values;
                            if (const auto* racks = m_config->option<ConfigOptionStrings>("extruder_rack_nozzle_diameter"))
                                values = racks->values;
                            if (values.size() <= extruder_idx)
                                values.resize(std::max(m_extruders_count, extruder_idx + 1), std::string());
                            if (values[extruder_idx] == text)
                                return;
                            values[extruder_idx] = text;
                            // No rack declared anywhere: the key's unused value again.
                            if (std::all_of(values.begin(), values.end(), [](const std::string& v) { return v.empty(); }))
                                values.clear();
                            m_config->set_key_value("extruder_rack_nozzle_diameter", new ConfigOptionStrings(values));
                            update_dirty();
                            on_value_change("extruder_rack_nozzle_diameter", boost::any(text));
                            update_rack_controls(extruder_idx);
                        };
                        edit->Bind(wxEVT_TEXT_ENTER, [commit, edit](wxCommandEvent&) {
                            const std::string text = into_u8(edit->GetValue());
                            wxGetApp().CallAfter([commit, text]() { commit(text); });
                        });
                        edit->Bind(wxEVT_KILL_FOCUS, [commit, edit](wxFocusEvent& evt) {
                            evt.Skip();
                            if (edit->IsBeingDeleted())
                                return;
                            const std::string text = into_u8(edit->GetValue());
                            wxGetApp().CallAfter([commit, text]() { commit(text); });
                        });
                        // Live: what is wrong with the text as it is typed (stored on Enter or on leaving the box).
                        edit->Bind(wxEVT_TEXT, [this, extruder_idx, edit](wxCommandEvent& evt) {
                            evt.Skip();
                            update_rack_error(extruder_idx, into_u8(edit->GetValue()));
                        });
                        for (wxWindow* w : std::initializer_list<wxWindow*>{ edit, label })
                            w->Bind(wxEVT_DESTROY, [this, extruder_idx, w](wxWindowDestroyEvent& evt) {
                                evt.Skip();
                                auto it = m_rack_controls.find(extruder_idx);
                                if (it != m_rack_controls.end() && (it->second.first.get() == w || it->second.second.get() == w))
                                    m_rack_controls.erase(it);
                            });
                        m_rack_controls[extruder_idx] = { wxWeakRef<wxTextCtrl>(edit), wxWeakRef<wxStaticText>(label) };
                        update_rack_controls(extruder_idx);
                        return sizer;
                    };
                    optgroup->append_line(rack_line);
                }
                // Per-nozzle process P9: the rack's slots in this project are set in the Extruder Settings dialog (the button above).

                optgroup = page->new_optgroup(L("Layer height limits"), L"param_layer_height");
                optgroup->append_single_option_line("min_layer_height", "", extruder_idx);
                optgroup->append_single_option_line("max_layer_height", "", extruder_idx);

                optgroup = page->new_optgroup(L("Position"), L"param_position");
                optgroup->append_single_option_line("extruder_offset", "", extruder_idx);

                // EdgeSlicer: part fan per tool (Klipper SET_FAN_SPEED at tool changes).
                optgroup = page->new_optgroup(L("Cooling Fan"), L"param_cooling_fan");
                optgroup->append_single_option_line("tool_part_fan_name", "", extruder_idx);

                //BBS: don't show retract related config menu in machine page
                // Per-variant retraction settings: the slot the slicer reads for this extruder.
                auto field = [this, extruder_idx](const char *key) { return int(extruder_field_index(key, extruder_idx)); };
                optgroup = page->new_optgroup(L("Retraction"), L"param_retraction");
                optgroup->append_single_option_line("retraction_length", "", field("retraction_length"));
                optgroup->append_single_option_line("retract_restart_extra", "", field("retract_restart_extra"));
                optgroup->append_single_option_line("retraction_speed", "", field("retraction_speed"));
                optgroup->append_single_option_line("deretraction_speed", "", field("deretraction_speed"));
                optgroup->append_single_option_line("retraction_minimum_travel", "", field("retraction_minimum_travel"));
                optgroup->append_single_option_line("retract_when_changing_layer", "", field("retract_when_changing_layer"));
                optgroup->append_single_option_line("wipe", "", field("wipe"));
                optgroup->append_single_option_line("wipe_distance", "", field("wipe_distance"));
                optgroup->append_single_option_line("retract_before_wipe", "", field("retract_before_wipe"));
                // Orca
                optgroup->append_single_option_line("retract_after_wipe", "", field("retract_after_wipe"));

                optgroup = page->new_optgroup(L("Z-Hop"), L"param_extruder_lift_enforcement");
                optgroup->append_single_option_line("retract_lift_enforce", "", field("retract_lift_enforce"));
                optgroup->append_single_option_line("z_hop_types", "", field("z_hop_types"));
                optgroup->append_single_option_line("z_hop", "", field("z_hop"));
                optgroup->append_single_option_line("z_hop_when_prime", "", field("z_hop_when_prime"));
                optgroup->append_single_option_line("travel_slope", "", field("travel_slope"));
                optgroup->append_single_option_line("retract_lift_above", "", field("retract_lift_above"));
                optgroup->append_single_option_line("retract_lift_below", "", field("retract_lift_below"));

                optgroup = page->new_optgroup(L("Retraction when switching material"), L"param_retraction_material_change");
                optgroup->append_single_option_line("retract_length_toolchange", "", field("retract_length_toolchange"));
                optgroup->append_single_option_line("retract_restart_extra_toolchange", "", field("retract_restart_extra_toolchange"));
                // do not display this params now
                optgroup->append_single_option_line("long_retractions_when_cut", "", field("long_retractions_when_cut"));
                optgroup->append_single_option_line("retraction_distances_when_cut", "", field("retraction_distances_when_cut"));

    #if 0
                //optgroup = page->new_optgroup(L("Preview"), -1, true);

                //auto reset_to_filament_color = [this, extruder_idx](wxWindow* parent) {
                //    m_reset_to_filament_color = new ScalableButton(parent, wxID_ANY, "undo", _L("Reset to Filament Color"),
                //                                                   wxDefaultSize, wxDefaultPosition, wxBU_LEFT | wxBU_EXACTFIT, true);
                //    ScalableButton* btn = m_reset_to_filament_color;
                //    btn->SetFont(Slic3r::GUI::wxGetApp().normal_font());
                //    btn->SetSize(btn->GetBestSize());
                //    auto sizer = new wxBoxSizer(wxHORIZONTAL);
                //    sizer->Add(btn);

                //    btn->Bind(wxEVT_BUTTON, [this, extruder_idx](wxCommandEvent& e)
                //    {
                //        std::vector<std::string> colors = static_cast<const ConfigOptionStrings*>(m_config->option("extruder_colour"))->values;
                //        colors[extruder_idx] = "";

                //        DynamicPrintConfig new_conf = *m_config;
                //        new_conf.set_key_value("extruder_colour", new ConfigOptionStrings(colors));
                //        load_config(new_conf);

                //        update_dirty();
                //        update();
                //    });

                //    return sizer;
                //};
                ////BBS
                //Line line = optgroup->create_single_option_line("extruder_colour", "", extruder_idx);
                //line.append_widget(reset_to_filament_color);
                //optgroup->append_line(line);
    #endif
        }
}
    // BBS. No extra extruder page for single physical extruder machine
    // # remove extra pages
    if (m_extruders_count < m_extruders_count_old)
        m_pages.erase(	m_pages.begin() + n_before_extruders + m_extruders_count,
                        m_pages.begin() + n_before_extruders + m_extruders_count_old);

    Thaw();

    m_extruders_count_old = m_extruders_count;

    if (from_initial_build && m_printer_technology == ptSLA)
        return; // next part of code is no needed to execute at this moment

    // Custom settings view: a page built just now may be a hidden one.
    if (const ViewFilter filter = view_filter(); filter.custom != nullptr)
        for (const PageShp& page : m_pages)
            if (page.get() != m_active_page)
                page->update_visibility(filter, false);
    rebuild_page_tree();

    // Reload preset pages with current configuration values
    reload_config();

    // apply searcher with current configuration
    apply_searcher();
}

// this gets executed after preset is loaded and before GUI fields are updated
void TabPrinter::on_preset_loaded()
{
    // Orca
    // update the extruders count field
    auto   *nozzle_diameter = dynamic_cast<const ConfigOptionFloats*>(m_config->option("nozzle_diameter"));
    size_t extruders_count = nozzle_diameter->values.size();
    // update the GUI field according to the number of nozzle diameters supplied
    extruders_count_changed(extruders_count);
}

void TabPrinter::update_pages()
{
    // update m_pages ONLY if printer technology is changed
    const PrinterTechnology new_printer_technology = m_presets->get_edited_preset().printer_technology();
    if (new_printer_technology == m_printer_technology)
        return;

    //clear all active pages before switching
    clear_pages();

    // set m_pages to m_pages_(technology before changing)
    m_printer_technology == ptFFF ? m_pages.swap(m_pages_fff) : m_pages.swap(m_pages_sla);

    // build Tab according to the technology, if it's not exist jet OR
    // set m_pages_(technology after changing) to m_pages
    // m_printer_technology will be set by Tab::load_current_preset()
    if (new_printer_technology == ptFFF)
    {
        if (m_pages_fff.empty())
        {
            build_fff();
            if (m_extruders_count > 1)
            {
                m_preset_bundle->update_multi_material_filament_presets();
                on_value_change("extruders_count", m_extruders_count);
            }
        }
        else
            m_pages.swap(m_pages_fff);

         wxGetApp().obj_list()->update_objects_list_filament_column(m_extruders_count);
    }
    else
        m_pages_sla.empty() ? build_sla() : m_pages.swap(m_pages_sla);

    rebuild_page_tree();
}

void TabPrinter::reload_config()
{
    refresh_flow_variant_view();
    Tab::reload_config();
    update_rate_note();

    // "extruders_count" doesn't update from the update_config(),
    // so update it implicitly
    if (m_active_page && m_active_page->title() == "Multimaterial")
        m_active_page->set_value("extruders_count", int(m_extruders_count));
}

void TabPrinter::activate_selected_page(std::function<void()> throw_if_canceled)
{
    Tab::activate_selected_page(throw_if_canceled);

    // "extruders_count" doesn't update from the update_config(),
    // so update it implicitly
    if (m_active_page && m_active_page->title() == "Multimaterial")
        m_active_page->set_value("extruders_count", int(m_extruders_count));
}

void TabPrinter::clear_pages()
{
    Tab::clear_pages();
    m_reset_to_filament_color = nullptr;
    m_rate_note = nullptr;
    m_sound_btn[0] = m_sound_btn[1] = nullptr;
    m_sound_note[0] = m_sound_note[1] = nullptr;
    m_gcode_sync_lines.clear();
    m_gcode_link_status = nullptr;
    m_gcode_link_button = nullptr;
}

static const char* sound_gcode_key(bool end) { return end ? "machine_end_gcode" : "machine_start_gcode"; }

wxSizer* TabPrinter::sound_create_widget(wxWindow* parent, bool end)
{
    const int em = em_unit(parent);
    auto* hsizer = new wxBoxSizer(wxHORIZONTAL);
    auto* btn = new Button(parent, (end ? _L("Ending sound") : _L("Startup sound")) + dots);
    btn->SetStyle(ButtonStyle::Confirm, ButtonType::Window);
    btn->SetToolTip(end ? _L("Make the tune this printer plays when a print finishes from a MIDI file")
                        : _L("Make the tune this printer plays at the start of a print from a MIDI file"));
    btn->Bind(wxEVT_BUTTON, [this, end](wxCommandEvent&) { edit_sound(end); });
    hsizer->Add(btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT | wxTOP, em / 2);
    m_sound_btn[end] = btn;
    const wxString sound_note = _L("Replaces the M1006 tune (from \"M1006 S1\" to \"M1006 W\") in the G-code above.");
    // Ellipsized, with the full text as tooltip: the line never widens the page.
    m_sound_note[end] = new wxStaticText(parent, wxID_ANY, sound_note, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
    m_sound_note[end]->SetToolTip(sound_note);
    m_sound_note[end]->SetMinSize(wxSize(em * 4, -1)); // may shrink below its text width
    m_sound_note[end]->SetFont(wxGetApp().normal_font());
    hsizer->Add(m_sound_note[end], 1, wxALIGN_CENTER_VERTICAL | wxTOP, em / 2);
    update_sound_widgets();
    return hsizer;
}

// Only G-code that already plays an M1006 tune gets the button: the printer's firmware understands
// M1006 (the stock X1, A1, A2L, P2S, H2, H3 and X2D start and end G-code do; P1P/P1S and X1E have
// none), and the tune has a known place to go. No tune is ever inserted where there was none.
void TabPrinter::update_sound_widgets()
{
    if (m_config == nullptr)
        return;
    for (int i = 0; i < 2; ++i) {
        const bool end = i == 1;
        if (m_sound_btn[i] == nullptr || !m_config->has(sound_gcode_key(end)))
            continue;
        const bool show = StartupSound::has_tune_block(m_config->opt_string(sound_gcode_key(end)));
        if (m_sound_btn[i]->IsShown() == show)
            continue;
        m_sound_btn[i]->Show(show);
        if (m_sound_note[i] != nullptr)
            m_sound_note[i]->Show(show);
        apply_folds();
        if (wxWindow* parent = m_sound_btn[i]->GetParent())
            parent->Layout();
    }
}

void TabPrinter::update_optional_rows()
{
    Tab::update_optional_rows();
    update_sound_widgets();
    update_gcode_link_widget();
}

void Tab::add_gcode_sync_line(ConfigOptionsGroupShp group, const std::string& key)
{
    Line line = Line{ "", "" };
    line.full_width = 1;
    line.widget = [this, key](wxWindow* parent) { return gcode_sync_create_widget(parent, key); };
    group->append_line(line);
}

wxSizer* Tab::gcode_sync_create_widget(wxWindow* parent, const std::string& key)
{
    const int em = em_unit(parent);
    auto* hsizer = new wxBoxSizer(wxHORIZONTAL);
    GcodeSyncLine line;
    // Buttons first, then the short status (as "Startup sound..." and its note), so the buttons are
    // in view at the default panel width.
    auto* compare = new Button(parent, _L("Compare with system") + dots);
    compare->SetStyle(ButtonStyle::Confirm, ButtonType::Window);
    compare->SetToolTip(m_type == Preset::TYPE_FILAMENT ? _L("Show this G-code side by side with the system filament's G-code")
                                                        : _L("Show this G-code side by side with the system printer's G-code"));
    compare->Bind(wxEVT_BUTTON, [this, key](wxCommandEvent&) {
        if (const GcodeSync::FieldStatus* st = gcode_sync_status(key))
            GcodeSyncUi::compare_with_system(this, m_presets->get_edited_preset().name, *st);
    });
    hsizer->Add(compare, 0, wxALIGN_CENTER_VERTICAL | wxTOP | wxRIGHT, em / 2);
    line.compare = compare;

    auto* review = new Button(parent, _L("Review update") + dots);
    review->SetStyle(ButtonStyle::Confirm, ButtonType::Window);
    review->SetToolTip(m_type == Preset::TYPE_FILAMENT
                           ? _L("Merge the system filament's newer G-code into yours, keep yours, or use the system G-code")
                           : _L("Merge the system printer's newer G-code into yours, keep yours, or use the system G-code"));
    review->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const std::string  name = m_presets->get_edited_preset().name;
        const Preset::Type type = m_type;
        // Not from inside the button's own event: review() may reload this page.
        wxGetApp().CallAfter([name, type] { GcodeSyncUi::review(wxGetApp().mainframe, name, type); });
    });
    hsizer->Add(review, 0, wxALIGN_CENTER_VERTICAL | wxTOP | wxRIGHT, em / 2);
    line.review = review;

    // Ellipsized rather than widening the page: never a horizontal scroll bar.
    line.status = new wxStaticText(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
    line.status->SetFont(wxGetApp().normal_font());
    line.status->SetMinSize(wxSize(em * 4, -1)); // may shrink below its text width
    hsizer->Add(line.status, 1, wxALIGN_CENTER_VERTICAL | wxTOP, em / 2);

    m_gcode_sync_lines[key] = line;
    update_gcode_sync_widgets();
    return hsizer;
}

// The status of one field of the edited printer (or filament) against its system parent, or nullptr
// when the preset is not a copy of a system preset. Classified again only when one of the texts changed.
const GcodeSync::FieldStatus* Tab::gcode_sync_status(const std::string& key)
{
    if (m_presets == nullptr)
        return nullptr;
    const Preset& edited = m_presets->get_edited_preset();
    const Preset* parent = edited.is_user() ? m_presets->get_preset_parent(edited) : nullptr;
    if (parent == nullptr || !parent->is_system)
        return nullptr;
    // The edited preset's own config (a filament's nozzle size view is a copy of it).
    std::string user_text, parent_text;
    if (!GcodeSync::get_gcode(edited.config, key, user_text) || !GcodeSync::get_gcode(parent->config, key, parent_text))
        return nullptr;
    // The base recorded in the preset's .info when it was saved (PR 2), if any.
    const auto         base_it     = edited.gcode_bases.find(key);
    const std::string  base_hash   = base_it == edited.gcode_bases.end() ? std::string() : base_it->second;
    const std::string  signature   = parent->name + "|" + GcodeSync::text_hash(user_text) + "|" + GcodeSync::text_hash(parent_text) +
                                    "|" + std::to_string(user_text.size()) + "|" + std::to_string(parent_text.size()) + "|" + base_hash;
    auto it = m_gcode_sync_cache.find(key);
    if (it == m_gcode_sync_cache.end() || it->second.first != signature) {
        const std::string vendor = parent->vendor ? parent->vendor->id : std::string();
        GcodeSync::FieldStatus st = GcodeSync::classify(key, user_text, parent_text,
                                                        GcodeSyncUi::history().texts(vendor, parent->name, key), base_hash);
        it = m_gcode_sync_cache.insert_or_assign(key, std::make_pair(signature, std::move(st))).first;
    }
    return &it->second.second;
}

void Tab::update_gcode_sync_widgets()
{
    for (auto& [key, line] : m_gcode_sync_lines) {
        if (line.status == nullptr || line.compare == nullptr || line.review == nullptr)
            continue;
        const GcodeSync::FieldStatus* st = gcode_sync_status(key);
        const bool show         = st != nullptr;
        const bool show_compare = show && st->state != GcodeSync::State::Follows;
        const bool show_review  = show && st->state == GcodeSync::State::UpdateAvailable;
        const wxString text     = show ? GcodeSyncUi::state_text(*st, GcodeSyncUi::is_kept(m_presets->get_edited_preset().name, *st))
                                       : wxString();
        bool changed = false;
        if (line.status->GetLabel() != text) {
            line.status->SetLabel(text);
            line.status->SetToolTip(text);
            changed = true;
        }
        changed |= line.status->Show(show);
        changed |= line.compare->Show(show_compare);
        changed |= line.review->Show(show_review);
        if (changed)
            apply_folds();
        if (changed)
            if (wxWindow* parent = line.status->GetParent())
                parent->Layout();
    }
}

wxSizer* TabPrinter::gcode_link_create_widget(wxWindow* parent)
{
    const int em = em_unit(parent);
    auto* hsizer = new wxBoxSizer(wxHORIZONTAL);
    auto* link = new Button(parent, _L("Link to system printer") + dots);
    link->SetStyle(ButtonStyle::Confirm, ButtonType::Window);
    link->SetToolTip(_L("Make this printer a copy of the closest system printer again, so it receives EdgeSlicer's G-code updates. "
                        "Your edited G-code is kept; nothing is saved until you save the printer."));
    link->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const std::string name = m_presets->get_edited_preset().name;
        // Not from inside the button's own event: linking reloads this page.
        wxGetApp().CallAfter([name] { GcodeSyncUi::offer_link(wxGetApp().mainframe, name); });
    });
    hsizer->Add(link, 0, wxALIGN_CENTER_VERTICAL | wxTOP | wxRIGHT, em / 2);
    m_gcode_link_button = link;

    m_gcode_link_status = new wxStaticText(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
    m_gcode_link_status->SetFont(wxGetApp().normal_font());
    m_gcode_link_status->SetMinSize(wxSize(em * 4, -1));
    hsizer->Add(m_gcode_link_status, 1, wxALIGN_CENTER_VERTICAL | wxTOP, em / 2);

    m_gcode_link_signature.clear();
    update_gcode_link_widget();
    return hsizer;
}

// Shown only for a printer with no system parent (detached, Create Printer) that resembles a system printer.
void TabPrinter::update_gcode_link_widget()
{
    if (m_gcode_link_status == nullptr || m_gcode_link_button == nullptr || m_presets == nullptr)
        return;
    const Preset& edited   = m_presets->get_edited_preset();
    const bool    detached = edited.printer_technology() == ptFFF && GcodeSync::is_detached(*m_presets, edited);
    if (detached) {
        // The search runs again only when a G-code text, the model or the nozzle changed.
        std::string signature = edited.name;
        for (const std::string& key : GcodeSync::machine_gcode_keys()) {
            std::string text;
            if (GcodeSync::get_gcode(edited.config, key, text))
                signature += "|" + GcodeSync::text_hash(text);
        }
        for (const char* key : {"printer_model", "printer_variant", "nozzle_diameter"})
            if (const ConfigOption* opt = edited.config.option(key))
                signature += "|" + opt->serialize();
        if (signature != m_gcode_link_signature) {
            m_gcode_link_signature  = signature;
            m_gcode_link_candidates = GcodeSync::attach_candidates(*m_presets, edited.config, GcodeSyncUi::history());
        }
    } else {
        m_gcode_link_signature.clear();
        m_gcode_link_candidates.clear();
    }
    const bool show = detached && !m_gcode_link_candidates.empty();
    wxString   text;
    if (show)
        text = GcodeSyncUi::link_text(m_gcode_link_candidates);
    bool changed = false;
    if (m_gcode_link_status->GetLabel() != text) {
        m_gcode_link_status->SetLabel(text);
        m_gcode_link_status->SetToolTip(text);
        changed = true;
    }
    changed |= m_gcode_link_status->Show(show);
    changed |= m_gcode_link_button->Show(show);
    if (changed)
        apply_folds();
    if (changed)
        if (wxWindow* parent = m_gcode_link_status->GetParent())
            parent->Layout();
}

void TabPrinter::edit_sound(bool end)
{
    if (m_config == nullptr)
        return;
    StartupSoundDialog dlg(this, end ? StartupSoundDialog::Target::End : StartupSoundDialog::Target::Start);
    if (dlg.ShowModal() != wxID_OK || dlg.tune_block().empty())
        return;
    std::string gcode = m_config->opt_string(sound_gcode_key(end));
    if (!StartupSound::replace_tune_block(gcode, dlg.tune_block())) {
        MessageDialog(this, end ? _L("Machine end G-code has no M1006 tune to replace.") : _L("Machine start G-code has no M1006 tune to replace."),
                      end ? _L("Ending sound") : _L("Startup sound"), wxOK | wxICON_WARNING).ShowModal();
        return;
    }
    set_custom_gcode(sound_gcode_key(end), gcode);
    update_dirty();
    update();
}

wxSizer* TabPrinter::rate_note_create_widget(wxWindow* parent)
{
    const int em = em_unit(parent);
    auto* vsizer = new wxBoxSizer(wxVERTICAL);
    m_rate_note = new wxStaticText(parent, wxID_ANY, wxEmptyString);
    m_rate_note->SetFont(wxGetApp().normal_font());
    vsizer->Add(m_rate_note, 0, wxEXPAND);

    auto* hsizer = new wxBoxSizer(wxHORIZONTAL);
    auto add_button = [parent, hsizer, em](const wxString& label, const wxString& tip, std::function<void()> on_click) {
        auto* btn = new Button(parent, label);
        btn->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
        btn->SetToolTip(tip);
        btn->Bind(wxEVT_BUTTON, [on_click](wxCommandEvent&) { on_click(); });
        hsizer->Add(btn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT | wxTOP, em / 2);
    };
    add_button(_L("Set my rate") + dots,
               _L("Your own cost per hour of printing for every nozzle variant of this printer model (or for this preset only). "
                  "Kept on this computer, never in the preset or in project files."),
               [this, parent]() { edit_machine_rate(parent, *m_presets); });
    add_button(_L("Costs") + dots, _L("Your filament prices and machine rates, in one window"),
               [parent]() { show_costs_dialog(parent, CostsDialog::Page::Machines); });
    vsizer->Add(hsizer, 0);
    update_rate_note();
    return vsizer;
}

void TabPrinter::update_rate_note()
{
    if (m_rate_note == nullptr || m_presets == nullptr || m_presets->get_edited_preset().printer_technology() != ptFFF)
        return;
    const wxString text = machine_rate_note(edited_machine_rate(*m_presets));
    if (m_rate_note->GetLabel() == text)
        return;
    m_rate_note->SetLabel(text);
    m_rate_note->SetToolTip(text);
    m_rate_note->Wrap(em_unit(m_rate_note) * 45);
    if (wxWindow* parent = m_rate_note->GetParent())
        parent->Layout();
}

std::vector<InputShaperType> input_shaper_types_for_flavor(GCodeFlavor flavor)
{
    switch (flavor) {
    case GCodeFlavor::gcfKlipper:
        return {
            InputShaperType::Default,
            InputShaperType::ZV,
            InputShaperType::MZV,
            InputShaperType::ZVD,
            InputShaperType::EI,
            InputShaperType::TwoHumpEI,
            InputShaperType::ThreeHumpEI,
            InputShaperType::Disable
        };
    case GCodeFlavor::gcfRepRapFirmware:
        return {
            InputShaperType::Default,
            InputShaperType::MZV,
            InputShaperType::ZVD,
            InputShaperType::ZVDD,
            InputShaperType::ZVDDD,
            InputShaperType::EI2,
            InputShaperType::EI3,
            InputShaperType::DAA,
            InputShaperType::Disable
        };
    case GCodeFlavor::gcfMarlinFirmware:
        return {
            InputShaperType::ZV,
            InputShaperType::Disable
        };
    default:
        return {
            InputShaperType::Default,
            InputShaperType::Disable
        };
    }
}

void TabPrinter::update_input_shaper_menu(GCodeFlavor flavor)
{
    if (m_presets->get_edited_preset().printer_technology() != ptFFF)
        return;

    const std::vector<InputShaperType> allowed = input_shaper_types_for_flavor(flavor);
    if (allowed.empty())
        return;

    const InputShaperType current = m_config->opt_enum<InputShaperType>("input_shaping_type");
    const bool needs_reset = std::find(allowed.begin(), allowed.end(), current) == allowed.end();
    const InputShaperType desired = needs_reset ? allowed.front() : current;

    // Edge: only rewrite the stored type while the override is on. Upstream rewrote it whenever the
    // page was shown, so merely opening Motion ability on a Marlin 2 printer (whose list has no
    // Default) turned its "Default" into "ZV" and marked the preset modified. With the override off
    // the type is never written; Marlin's M593 has no type either.
    if (needs_reset && current != desired && m_config->opt_bool("input_shaping_emit")) {
        DynamicPrintConfig new_conf = *m_config;
        new_conf.set_key_value("input_shaping_type", new ConfigOptionEnum<InputShaperType>(desired));
        m_config_manipulation.apply(m_config, &new_conf);
    }

    Page* owning_page = nullptr;
    Field* field = get_field("input_shaping_type", &owning_page);
    if (field == nullptr)
        return;

    auto choice_field = dynamic_cast<Choice*>(field);
    if (choice_field == nullptr)
        return;

    auto combo = dynamic_cast<ComboBox*>(choice_field->getWindow());
    if (combo == nullptr)
        return;

    const ConfigOptionDef* def = m_config->def()->get("input_shaping_type");
    if (def == nullptr)
        return;

    const auto& labels = def->enum_labels;
    const auto& values = def->enum_values;

    wxWindowUpdateLocker locker(combo);
    combo->Clear();

    for (InputShaperType type : allowed) {
        const size_t idx = static_cast<size_t>(type);
        wxString label;
        if (idx < labels.size() && !labels[idx].empty())
            label = _(labels[idx]);
        else if (idx < values.size())
            label = wxString::FromUTF8(values[idx].c_str());
        else
            label = wxString::Format("%d", static_cast<int>(type));

        combo->Append(label, wxNullBitmap,
            reinterpret_cast<void*>(static_cast<uintptr_t>(static_cast<int>(type))));
    }

    if (combo->GetCount() == 0)
        return;

    choice_field->set_value(static_cast<int>(desired), false);
}

void TabPrinter::on_bed_leveling_tool_changed()
{
    if (m_config == nullptr || !m_config->has("bed_leveling_tool") || !m_config->has("machine_start_gcode") ||
        m_config->opt_int("bed_leveling_tool") == 0)
        return;
    const std::string start = m_config->opt_string("machine_start_gcode");
    if (BedLevelingTool::start_gcode_uses_placeholder(start))
        return;

    wxWindow     *dlg_parent   = wxGetApp().plater() ? static_cast<wxWindow *>(wxGetApp().plater()) : this;
    const Preset *parent       = m_presets->get_selected_preset_parent();
    const std::string parent_start = (parent != nullptr && parent->config.has("machine_start_gcode")) ?
                                         parent->config.opt_string("machine_start_gcode") : std::string();
    if (parent == nullptr || !BedLevelingTool::start_gcode_uses_placeholder(parent_start)) {
        MessageDialog dlg(dlg_parent,
                          _L("This printer's start G-code does not use the bed_leveling_extruder placeholder, so Bed leveling "
                             "tool has no effect: the bed is leveled with the first tool. The Snapmaker U1 profiles show how "
                             "a start G-code uses it."),
                          _L("Bed leveling tool"), wxOK | wxICON_INFORMATION);
        dlg.ShowModal();
        return;
    }

    // Nothing changes without the user's click; the edit goes to the unsaved preset like any other.
    const wxString parent_name = from_u8(parent->name);
    std::string    new_start;
    if (std::optional<std::string> updated = BedLevelingTool::update_start_gcode_blocks(start, parent_start)) {
        RichMessageDialog dlg(dlg_parent,
                              format_wxstr(_L("This printer's start G-code is customised and does not use the bed leveling "
                                              "tool yet, so the bed would still be leveled with the first tool.\n\n"
                                              "EdgeSlicer can update only the bed leveling blocks (rough home, nozzle clean, "
                                              "Z home, bed mesh and the switch back to the first tool) from \"%1%\" and keep "
                                              "every other edit of yours."),
                                           parent_name),
                              _L("Bed leveling tool"), wxYES_NO | wxICON_QUESTION);
        dlg.SetYesNoLabels(format_wxstr(_L("Update the bed leveling blocks from %1%"), parent_name), _L("Cancel"));
        if (dlg.ShowModal() != wxID_YES)
            return;
        new_start = std::move(*updated);
    } else {
        RichMessageDialog dlg(dlg_parent,
                              format_wxstr(_L("This printer's start G-code is customised and does not use the bed leveling "
                                              "tool, so the bed would still be leveled with the first tool. Its leveling "
                                              "blocks differ from the stock ones, so EdgeSlicer cannot update them safely.\n\n"
                                              "You can use the start G-code of \"%1%\" instead. This replaces your custom "
                                              "start G-code: your edits to it are lost."),
                                           parent_name),
                              _L("Bed leveling tool"), wxYES_NO | wxICON_WARNING);
        dlg.SetYesNoLabels(format_wxstr(_L("Use %1%'s start G-code"), parent_name), _L("Cancel"));
        if (dlg.ShowModal() != wxID_YES)
            return;
        new_start = parent_start;
    }
    DynamicPrintConfig new_conf = *m_config;
    new_conf.set_key_value("machine_start_gcode", new ConfigOptionString(new_start));
    load_config(new_conf);
}

void TabPrinter::on_gcode_flavor_changed()
{
    auto* flavor_option = m_config->option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor");
    if (!flavor_option)
        return;
    update_input_shaper_menu(flavor_option->value);
}

void TabPrinter::update_rack_error(size_t extruder, const std::string& text)
{
    auto it = m_rack_controls.find(extruder);
    // P9 (owner crash report, H2C Extruder 2): the controls are tracked weakly; a page that was cleared took them with it.
    if (it != m_rack_controls.end() && (it->second.first.get() == nullptr || it->second.second.get() == nullptr)) {
        m_rack_controls.erase(it);
        return;
    }
    if (it == m_rack_controls.end() || m_config == nullptr)
        return;
    const auto*       nozzles = m_config->option<ConfigOptionFloats>("nozzle_diameter");
    const double      own     = nozzles != nullptr && extruder < nozzles->values.size() ? nozzles->values[extruder] : 0.;
    const std::string error   = validate_rack_nozzle_text(text, own);
    const wxString    label   = error.empty() ? wxString() : _L("Not usable") + ": " + from_u8(error);
    wxStaticText*     note    = it->second.second;
    if (note->GetLabel() != label || note->IsShown() != !label.empty()) {
        note->SetLabel(label);
        note->SetToolTip(label);
        note->Show(!label.empty());
        if (wxWindow* parent = note->GetParent())
            parent->Layout();
    }
}

std::vector<double> TabPrinter::project_size_choices() const
{
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return {};
    std::vector<double> current = bundle->effective_nozzle_diameters();
    const std::vector<double> preset = bundle->preset_nozzle_diameters();
    current.insert(current.end(), preset.begin(), preset.end());
    return Slic3r::nozzle_size_choices(current, bundle->printers.diameters_of_selected_printer()); // the free function, not Tab::nozzle_size_choices
}

void TabPrinter::update_project_nozzle_size(size_t extruder)
{
    auto it = m_project_size_controls.find(extruder);
    // P9 (owner crash report, H2C Extruder 2): the picker is tracked weakly; a page that was cleared took it with it.
    if (it != m_project_size_controls.end() && it->second.get() == nullptr) {
        m_project_size_controls.erase(it);
        return;
    }
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (it == m_project_size_controls.end() || bundle == nullptr)
        return;
    ComboBox* combo = it->second;
    // The edited preset's own size (it may be edited on this page right now), then the project's override.
    const std::vector<double> preset    = bundle->preset_nozzle_diameters();
    const std::vector<double> override_values = nozzle_diameter_override_values(bundle->project_config);
    const double preset_size = extruder < preset.size() ? preset[extruder] : 0.;
    const double own         = extruder < override_values.size() && override_values[extruder] > 0. ? override_values[extruder] : 0.;
    const std::vector<double> sizes = project_size_choices();
    combo->Clear();
    combo->Append(wxString::Format(_L("Printer preset (%s mm)"), from_u8(format_diameter_to_str(preset_size))));
    int sel = 0;
    for (size_t i = 0; i < sizes.size(); ++i) {
        combo->Append(from_u8(format_diameter_to_str(sizes[i])) + " mm");
        if (own > 0. && same_nozzle_diameter(sizes[i], own))
            sel = int(i + 1);
    }
    combo->SetSelection(sel);
    combo->Enable(m_presets != nullptr && m_presets->get_edited_preset().printer_technology() == ptFFF);
}

void TabPrinter::update_project_nozzle_sizes()
{
    for (size_t e = 0; e < m_extruders_count; ++e) {
        update_project_nozzle_size(e);
        update_project_rack(e); // P9
    }
}

void TabPrinter::update_project_rack(size_t extruder)
{
    auto it = m_project_rack_controls.find(extruder);
    // P9: tracked weakly, as above.
    if (it != m_project_rack_controls.end() && (it->second.first.get() == nullptr || it->second.second.get() == nullptr)) {
        m_project_rack_controls.erase(it);
        return;
    }
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (it == m_project_rack_controls.end() || bundle == nullptr || m_config == nullptr)
        return;
    const std::string text   = bundle->rack_nozzle_override(extruder);
    // A nullable vector: read it as one (a nil entry is no rack).
    const auto*       counts = dynamic_cast<const ConfigOptionIntsNullable*>(m_config->option("extruder_max_nozzle_count"));
    const bool        rack   = counts != nullptr && extruder < counts->values.size() && !counts->is_nil(extruder) && counts->values[extruder] > 1;
    wxTextCtrl*       edit   = it->second.first;
    if (into_u8(edit->GetValue()) != text)
        edit->ChangeValue(from_u8(text));
    // A printer with a nozzle rack, or a project that already sets one (so it can be cleared).
    edit->Enable(rack || !text.empty());
    edit->SetToolTip(rack || !text.empty() ? wxString() : _L("This printer has no nozzle rack."));
    update_project_rack_error(extruder, text);
}

void TabPrinter::update_project_rack_error(size_t extruder, const std::string& text)
{
    auto it = m_project_rack_controls.find(extruder);
    // P9: tracked weakly, as above.
    if (it != m_project_rack_controls.end() && (it->second.first.get() == nullptr || it->second.second.get() == nullptr)) {
        m_project_rack_controls.erase(it);
        return;
    }
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (it == m_project_rack_controls.end() || bundle == nullptr)
        return;
    // Against the size this extruder carries in the project (P7).
    const std::vector<double> sizes = bundle->effective_nozzle_diameters();
    const std::string error = validate_rack_nozzle_text(text, extruder < sizes.size() ? sizes[extruder] : 0.);
    const wxString    label = error.empty() ? wxString() : _L("Not usable") + ": " + from_u8(error);
    wxStaticText*     note  = it->second.second;
    if (note->GetLabel() != label || note->IsShown() != !label.empty()) {
        note->SetLabel(label);
        note->SetToolTip(label);
        note->Show(!label.empty());
        if (wxWindow* parent = note->GetParent())
            parent->Layout();
    }
}

void TabPrinter::update_rack_controls(size_t extruder)
{
    auto it = m_rack_controls.find(extruder);
    // P9 (owner crash report, H2C Extruder 2): the controls are tracked weakly; a page that was cleared took them with it.
    if (it != m_rack_controls.end() && (it->second.first.get() == nullptr || it->second.second.get() == nullptr)) {
        m_rack_controls.erase(it);
        return;
    }
    if (it == m_rack_controls.end() || m_config == nullptr)
        return;
    const auto*       racks  = m_config->option<ConfigOptionStrings>("extruder_rack_nozzle_diameter");
    const std::string text   = racks != nullptr && extruder < racks->values.size() ? racks->values[extruder] : std::string();
    const auto*       counts = m_config->option<ConfigOptionInts>("extruder_max_nozzle_count");
    const bool        rack   = counts != nullptr && extruder < counts->values.size() && counts->values[extruder] > 1;
    wxTextCtrl*       edit   = it->second.first;
    if (into_u8(edit->GetValue()) != text)
        edit->ChangeValue(from_u8(text));
    // Editable on a printer with a nozzle rack, or where a rack is already declared (so it can be cleared).
    edit->Enable(rack || !text.empty());
    edit->SetToolTip(rack || !text.empty() ? wxString() : _L("This printer has no nozzle rack."));
    update_rack_error(extruder, text);
}

void TabPrinter::toggle_options()
{
    if (!m_active_page || m_presets->get_edited_preset().printer_technology() == ptSLA)
        return;

    // Per-nozzle process P5: the rack nozzle size boxes follow the printer.
    for (size_t e = 0; e < m_extruders_count; ++e)
        update_rack_controls(e);
    // Per-nozzle process P7: so do the project nozzle size pickers.
    update_project_nozzle_sizes();
    update_sound_widgets();
    update_gcode_sync_widgets();
    update_gcode_link_widget();

    //BBS: whether the preset is Bambu Lab printer
    bool is_BBL_printer = false;
    if (m_preset_bundle) {
       is_BBL_printer = wxGetApp().preset_bundle->is_bbl_vendor();
    }

    bool have_multiple_extruders = true;
    //m_extruders_count > 1;
    //if (m_active_page->title() == "Custom G-code") {
    //    toggle_option("change_filament_gcode", have_multiple_extruders);
    //}
    if (m_active_page->title() == L("Basic information")) {

        // SoftFever: hide BBL specific settings
        for (auto el : {"scan_first_layer", "bbl_calib_mark_logo", "bbl_use_printhost"})
            toggle_line(el, is_BBL_printer);

        // SoftFever: hide non-BBL settings
        for (auto el : {"use_firmware_retraction", "use_relative_e_distances", "support_multi_bed_types", "pellet_modded_printer", "bed_mesh_max", "bed_mesh_min", "bed_mesh_probe_distance", "adaptive_bed_mesh_margin", "thumbnails"})
          toggle_line(el, !is_BBL_printer);

        // Orca #11582: power loss recovery G-code exists for Bambu Lab printers and Marlin 2 only.
        const auto *flavor = m_config->option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor");
        toggle_line("enable_power_loss_recovery", is_BBL_printer || (flavor && flavor->value == gcfMarlinFirmware));

        // "Unload filaments after print" is a Snapmaker tool-changer preference: the flag goes
        // to the printer with the print start, and only that firmware's PRINT_END acts on it.
        toggle_line("unload_filaments_at_end", is_snapmaker_toolchanger(*m_config));

        // EdgeSlicer Bed leveling tool: only a printer with several tools has one to pick.
        toggle_line("bed_leveling_tool", m_extruders_count > 1);

        // Orca #14685: the cooling filter and air filtration are alternative accessories on one duct;
        // show the one the printer profile declares (support_cooling_filter), like Bambu Studio.
        const bool cooling_filter_printer = m_config->opt_bool("support_cooling_filter");
        toggle_line("support_air_filtration", !cooling_filter_printer);
        toggle_line("cooling_filter_enabled", cooling_filter_printer);
    }

    if (m_active_page->title() == L("Multimaterial")) {
        // Orca #12781: Bambu Lab printers always use the Type 1 tower, so they never see the choice.
        // The ramming / loading options below drive the Type 2 tower (WipeTower2) only.
        toggle_line("wipe_tower_type", !is_BBL_printer);
        const bool supports_wipe_tower_2 = !is_BBL_printer && m_config->opt_enum<WipeTowerType>("wipe_tower_type") == WipeTowerType::Type2;

        // SoftFever: hide specific settings for BBL printer
        for (auto el : {
                 "enable_filament_ramming",
                 "cooling_tube_retraction",
                 "cooling_tube_length",
                 "parking_pos_retraction",
                 "extra_loading_move",
                 "high_current_on_filament_swap",
             })
            toggle_option(el, supports_wipe_tower_2);

        auto bSEMM = m_config->opt_bool("single_extruder_multi_material");
        if (!bSEMM && m_config->opt_bool("manual_filament_change")) {
            DynamicPrintConfig new_conf = *m_config;
            new_conf.set_key_value("manual_filament_change", new ConfigOptionBool(false));
            load_config(new_conf);
        }
        toggle_option("extruders_count", !bSEMM);
        toggle_option("manual_filament_change", bSEMM);
        toggle_line("multiace_purge_from_flush_volumes", has_virtual_tools(*m_config));
        toggle_option("purge_in_prime_tower", bSEMM && supports_wipe_tower_2);

        // Orca #13703: "Tool change on wipe tower" only makes sense for multi-extruder (multi-toolhead) printers
        // using the Type 2 wipe tower. SEMM already always travels to the tower
        // as part of the purge, so the option is irrelevant there.
        const size_t extruders_count = m_config->option<ConfigOptionFloats>("nozzle_diameter")->size();
        toggle_option("tool_change_on_wipe_tower", !bSEMM && supports_wipe_tower_2 && extruders_count > 1);
        // Orca #15144: same scope as the option above.
        toggle_option("wait_for_temp_on_wipe_tower", !bSEMM && supports_wipe_tower_2 && extruders_count > 1);
        toggle_option("toolchange_prime_in_model", !bSEMM && extruders_count > 1);

        // Edge (tower cool phase 3, 5.3): the tower dwell's rate and cap are shown on other printers and live where the
        // tower reads them (precool_field_use(): Enable pre-heating on a tool changer with the Type 2 tower).
        const bool dwell = precool_field_use(*m_config, is_BBL_printer).tower_dwell;
        toggle_line("hotend_cooling_rate#0", !is_BBL_printer);
        toggle_line("tower_precool_max_time", !is_BBL_printer);
        // Edge (consistent layer time PR 8): both rates also time the nozzle temperature dip of consistent layer time
        // (any other printer, single nozzle included), so they stay editable there.
        toggle_line("hotend_heating_rate#0", !is_BBL_printer);
        toggle_option("hotend_cooling_rate", !is_BBL_printer, 0);
        toggle_option("hotend_heating_rate", !is_BBL_printer, 0);
        toggle_option("tower_precool_max_time", dwell);
    }
    wxString extruder_number;
    long val = 1;
    if ( m_active_page->title().IsSameAs(L("Extruder")) ||
        (m_active_page->title().StartsWith("Extruder ", &extruder_number) && extruder_number.ToLong(&val) &&
        val > 0 && (size_t)val <= m_extruders_count))
    {
        size_t i = size_t(val - 1);
        // The value index of extruder i for `key` (its variant slot on a per-variant printer).
        auto at = [this, i](const char *key) { return int(extruder_field_index(key, i)); };
        bool have_retract_length = m_config->opt_float("retraction_length", at("retraction_length")) > 0;

        // when using firmware retraction, firmware decides retraction length
        bool use_firmware_retraction = m_config->opt_bool("use_firmware_retraction");
        toggle_option("retraction_length", !use_firmware_retraction, at("retraction_length"));

        // user can customize travel length if we have retraction length or we"re using
        // firmware retraction
        toggle_option("retraction_minimum_travel", have_retract_length || use_firmware_retraction, at("retraction_minimum_travel"));

        // user can customize other retraction options if retraction is enabled
        //BBS
        bool retraction = have_retract_length || use_firmware_retraction;
        std::vector<std::string> vec = {"z_hop", "retract_when_changing_layer"};
        for (auto el : vec)
            toggle_option(el, retraction, at(el.c_str()));

        // retract lift above / below + enforce only applies if using retract lift
        vec.resize(0);
        vec = {"retract_lift_above", "retract_lift_below", "retract_lift_enforce"};
        for (auto el : vec)
          toggle_option(el, retraction && (m_config->opt_float("z_hop", at("z_hop")) > 0), at(el.c_str()));

        // some options only apply when not using firmware retraction
        vec.resize(0);
        vec = {"retraction_speed", "deretraction_speed", "retract_restart_extra", "wipe_distance"};
        for (auto el : vec)
            //BBS
            toggle_option(el, retraction && !use_firmware_retraction, at(el.c_str()));

        bool wipe = retraction && m_config->opt_bool("wipe", at("wipe"));
        // Orca (#11015): before and after shares add up to at most 100%.
        // Orca #17302: a firmware retraction happens entirely before the wipe, whatever the split is set to.
        {
            const auto percent_at = [this, &at](const char *key) {
                const auto *opt = m_config->option<ConfigOptionPercents>(key);
                return opt == nullptr || opt->values.empty() ? 0. : opt->get_at(size_t(at(key)));
            };
            toggle_option("retract_before_wipe", wipe && !use_firmware_retraction && !is_approx(percent_at("retract_after_wipe"), 100.), at("retract_before_wipe"));
            toggle_option("retract_after_wipe", wipe && !use_firmware_retraction && !is_approx(percent_at("retract_before_wipe"), 100.), at("retract_after_wipe"));
        }
        // BBS
        toggle_option("wipe_distance", wipe, at("wipe_distance"));

        toggle_option("retract_length_toolchange", have_multiple_extruders, at("retract_length_toolchange"));

        bool toolchange_retraction = m_config->opt_float("retract_length_toolchange", at("retract_length_toolchange")) > 0;
        toggle_option("retract_restart_extra_toolchange", have_multiple_extruders && toolchange_retraction, at("retract_restart_extra_toolchange"));

        toggle_option("long_retractions_when_cut", !use_firmware_retraction && m_config->opt_int("enable_long_retraction_when_cut"), at("long_retractions_when_cut"));
        // The line of this extruder's page, keyed by the value it edits (not #0, which is on the first page only).
        toggle_line("retraction_distances_when_cut#" + std::to_string(at("retraction_distances_when_cut")),
                    m_config->opt_bool("long_retractions_when_cut", at("long_retractions_when_cut")));
        //toggle_option("retraction_distances_when_cut", m_config->opt_bool("long_retractions_when_cut",i),i);

        toggle_option("travel_slope", m_config->opt_enum("z_hop_types", at("z_hop_types")) != ZHopType::zhtNormal, at("travel_slope"));
    }

    if (m_active_page->title() == L("Motion ability")) {
        auto gcf = m_config->option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")->value;
        update_input_shaper_menu(gcf);

        // Orca: use booleans to avoid repeated comparisons with enum values
        const bool gcf_is_marlin_legacy = gcf == GCodeFlavor::gcfMarlinLegacy;
        const bool gcf_is_marlin_firmware = gcf == GCodeFlavor::gcfMarlinFirmware;
        const bool gcf_is_klipper = gcf == GCodeFlavor::gcfKlipper;
        const bool gcf_is_reprap_firmware = gcf == GCodeFlavor::gcfRepRapFirmware;

        bool silent_mode = m_config->opt_bool("silent_mode");
        int  max_field   = silent_mode ? 2 : 1;
        for (int i = 0; i < max_field; ++i)
            toggle_option("machine_max_acceleration_travel", !gcf_is_marlin_legacy && !gcf_is_klipper, i);
        toggle_line("machine_max_acceleration_travel", !gcf_is_marlin_legacy && !gcf_is_klipper);
        for (int i = 0; i < max_field; ++i)
            toggle_option("machine_max_junction_deviation", gcf_is_marlin_firmware, i);
        toggle_line("machine_max_junction_deviation", gcf_is_marlin_firmware);

        // Check if junction deviation value is non-zero and firmware is Marlin
        bool enable_jerk = !gcf_is_marlin_firmware;
        if (gcf_is_marlin_firmware) {
            const auto *junction_deviation = m_config->option<ConfigOptionFloats>("machine_max_junction_deviation");
            if (junction_deviation != nullptr) {
                const auto &values = junction_deviation->values;
                enable_jerk = std::all_of(values.begin(), values.end(), [](double val) { return val == 0.0; });
            } else {
                enable_jerk = true;
            }
        }
        for (int i = 0; i < max_field; ++i) {
            toggle_option("machine_max_jerk_x", enable_jerk, i);
            toggle_option("machine_max_jerk_y", enable_jerk, i);
            toggle_option("machine_max_jerk_z", enable_jerk, i);
            toggle_option("machine_max_jerk_e", enable_jerk, i);
        }

        bool emittable_limits = gcf_is_marlin_legacy || gcf_is_marlin_firmware || gcf_is_reprap_firmware;
        toggle_option("emit_machine_limits_to_gcode", emittable_limits);

        bool resonance_avoidance = m_config->opt_bool("resonance_avoidance");
        toggle_option("min_resonance_avoidance_speed", resonance_avoidance);
        toggle_option("max_resonance_avoidance_speed", resonance_avoidance);

        // Edge: Klipper takes the override too (SET_INPUT_SHAPER, whatever emit_machine_limits_to_gcode says);
        // Bambu printers never get it.
        bool input_shaping_compatible = (gcf_is_marlin_firmware || gcf_is_reprap_firmware || gcf_is_klipper) && !is_BBL_printer;

        for (auto is : {"input_shaping_emit", "input_shaping_type", "input_shaping_freq_x", "input_shaping_freq_y",
                            "input_shaping_damp_x", "input_shaping_damp_y"})
                toggle_line(is, input_shaping_compatible);

        if (input_shaping_compatible) {
            bool emit_machine_limits_to_gcode = gcf_is_klipper || m_config->opt_bool("emit_machine_limits_to_gcode");
            toggle_option("input_shaping_emit", emit_machine_limits_to_gcode);
            bool input_shaping_emit = emit_machine_limits_to_gcode && m_config->opt_bool("input_shaping_emit");
            toggle_option("input_shaping_type", input_shaping_emit);
            toggle_option("input_shaping_freq_x", input_shaping_emit);
            toggle_option("input_shaping_freq_y", input_shaping_emit && !gcf_is_reprap_firmware);
            toggle_option("input_shaping_damp_x", input_shaping_emit);
            toggle_option("input_shaping_damp_y", input_shaping_emit && !gcf_is_reprap_firmware);
        }
    }
}

void TabPrinter::update()
{
    m_update_cnt++;
    m_presets->get_edited_preset().printer_technology() == ptFFF ? update_fff() : update_sla();
    m_update_cnt--;

    update_description_lines();
    update_rate_note();
    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();

    if (m_update_cnt == 0)
        wxGetApp().mainframe->on_config_changed(m_config);
}

void TabPrinter::update_fff()
{
    if (m_use_silent_mode != m_config->opt_bool("silent_mode"))	{
        m_rebuild_kinematics_page = true;
        m_use_silent_mode = m_config->opt_bool("silent_mode");
    }

    toggle_options();
}

void TabPrinter::update_sla()
{ ; }

void Tab::update_ui_items_related_on_parent_preset(const Preset* selected_preset_parent)
{
    m_is_default_preset = selected_preset_parent != nullptr && selected_preset_parent->is_default;

    m_bmp_non_system = selected_preset_parent ? &m_bmp_value_unlock : &m_bmp_white_bullet;
    m_ttg_non_system = selected_preset_parent ? &m_ttg_value_unlock : &m_ttg_white_bullet_ns;
    m_tt_non_system  = selected_preset_parent ? &m_tt_value_unlock  : &m_ttg_white_bullet_ns;
}

//BBS: reactive the preset combo box
void Tab::reactive_preset_combo_box()
{
    if (!m_presets_choice) return;
    //BBS: add workaround to fix the issue caused by wxwidget 3.15 upgrading
    m_presets_choice->Enable(false);
    m_presets_choice->Enable(true);
}

// Initialize the UI from the current preset
void Tab::load_current_preset()
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": enter");
    // Another preset: its own "shown anyway" lines (update_changed_ui adds them back); maybe another printer.
    m_view_exceptions.clear();
    m_view_unsaved.clear();
    refresh_view_printer_flag();
    // Per-nozzle process P8: a tool's profile shown after another preset was selected for it: the tool uses that one now,
    // and the plate-wide settings show the Plate's values again.
    if (m_type == Preset::TYPE_PRINT && m_preset_bundle != nullptr && m_preset_bundle->nozzle_tool_view() >= 0)
        m_preset_bundle->nozzle_tool_view_sync();
    const Preset& preset = m_presets->get_edited_preset();

    update_btns_enabling();

    update();
    if (m_type == Slic3r::Preset::TYPE_PRINTER) {
        // For the printer profile, generate the extruder pages.
        if (preset.printer_technology() == ptFFF)
            on_preset_loaded();
        else
            wxGetApp().obj_list()->update_objects_list_filament_column(1);
    }

    // Reload preset pages with the new configuration values.
    reload_config();

    // Refresh field decorations (orange/modified markers) after reload.
    // Without this, stale decorations from a previous dirty state persist
    // even after discard_current_changes() resets the config.
    update_changed_ui();

    update_ui_items_related_on_parent_preset(m_presets->get_selected_preset_parent());

//	m_undo_to_sys_btn->Enable(!preset.is_default);

#if 0
    // use CallAfter because some field triggers schedule on_change calls using CallAfter,
    // and we don't want them to be called after this update_dirty() as they would mark the
    // preset dirty again
    // (not sure this is true anymore now that update_dirty is idempotent)
    wxTheApp->CallAfter([this]
#endif
    {
        // checking out if this Tab exists till this moment
        if (!wxGetApp().checked_tab(this))
            return;
        update_tab_ui();

        // update show/hide tabs
        if (m_type == Slic3r::Preset::TYPE_PRINTER) {
            const PrinterTechnology printer_technology = m_presets->get_edited_preset().printer_technology();
            if (printer_technology != static_cast<TabPrinter*>(this)->m_printer_technology)
            {
                // The change of the technology requires to remove some of unrelated Tabs
                // During this action, wxNoteBook::RemovePage invoke wxEVT_NOTEBOOK_PAGE_CHANGED
                // and as a result a function select_active_page() is called fron Tab::OnActive()
                // But we don't need it. So, to avoid activation of the page, set m_active_page to NULL
                // till unusable Tabs will be deleted
                Page* tmp_page = m_active_page;
                m_active_page = nullptr;
                for (auto tab : wxGetApp().tabs_list) {
                    if (tab->type() == Preset::TYPE_PRINTER) { // Printer tab is shown every time
                        int cur_selection = wxGetApp().tab_panel()->GetSelection();
                        if (cur_selection != 0)
                            wxGetApp().tab_panel()->SetSelection(wxGetApp().tab_panel()->GetPageCount() - 1);
                        continue;
                    }
                    if (tab->supports_printer_technology(printer_technology))
                    {
#ifdef _MSW_DARK_MODE
                        if (!wxGetApp().tabs_as_menu()) {
                            std::string bmp_name = tab->type() == Slic3r::Preset::TYPE_FILAMENT      ? "spool" :
                                                   tab->type() == Slic3r::Preset::TYPE_SLA_MATERIAL  ? "" : "cog";
                            tab->Hide(); // #ys_WORKAROUND : Hide tab before inserting to avoid unwanted rendering of the tab
                            dynamic_cast<Notebook*>(wxGetApp().tab_panel())->InsertPage(wxGetApp().tab_panel()->FindPage(this), tab, tab->title(), bmp_name);
                        }
                        else
#endif
                            wxGetApp().tab_panel()->InsertPage(wxGetApp().tab_panel()->FindPage(this), tab, tab->title(), "");
                        #ifdef __linux__ // the tabs apparently need to be explicitly shown on Linux (pull request #1563)
                            int page_id = wxGetApp().tab_panel()->FindPage(tab);
                            wxGetApp().tab_panel()->GetPage(page_id)->Show(true);
                        #endif // __linux__
                    }
                    else {
                        int page_id = wxGetApp().tab_panel()->FindPage(tab);
                        wxGetApp().tab_panel()->GetPage(page_id)->Show(false);
                        wxGetApp().tab_panel()->RemovePage(page_id);
                    }
                }
                static_cast<TabPrinter*>(this)->m_printer_technology = printer_technology;
                m_active_page = tmp_page;
#ifdef _MSW_DARK_MODE
                if (!wxGetApp().tabs_as_menu())
                    dynamic_cast<Notebook*>(wxGetApp().tab_panel())->SetPageImage(wxGetApp().tab_panel()->FindPage(this), printer_technology == ptFFF ? "printer" : "sla_printer");
#endif
            }
            on_presets_changed();
            if (printer_technology == ptFFF) {
                static_cast<TabPrinter*>(this)->m_initial_extruders_count = static_cast<const ConfigOptionFloats*>(m_presets->get_selected_preset().config.option("nozzle_diameter"))->values.size(); //static_cast<TabPrinter*>(this)->m_extruders_count;
                const Preset* parent_preset = m_presets->get_selected_preset_parent();
                static_cast<TabPrinter*>(this)->m_sys_extruders_count = parent_preset == nullptr ? 0 :
                    static_cast<const ConfigOptionFloats*>(parent_preset->config.option("nozzle_diameter"))->values.size();
            }
        }
        else {
            on_presets_changed();
            if (m_type == Preset::TYPE_SLA_PRINT || m_type == Preset::TYPE_PRINT)
                update_frequently_changed_parameters();
        }
        m_opt_status_value = (m_presets->get_selected_preset_parent() ? osSystemValue : 0) | osInitValue;
        init_options_list();
        update_visibility();
        update_changed_ui();
        // Per-nozzle process P8.
        if (m_type == Preset::TYPE_PRINT)
            if (auto* print_tab = dynamic_cast<TabPrint*>(this))
                print_tab->refresh_tool_selector();
    }
#if 0
    );
#endif
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": exit");
}

void Tab::select_page_by_title(const wxString& title)
{
    if (title.IsEmpty())
        return;
    const wxString shown = translate_category(title, m_type);
    const int      sel   = m_tabctrl->GetSelection();
    // P9: both have to agree. The P8 version only looked at m_active_page, so a tab control left on another entry (or a page
    // list rebuilt under the same control selection, m_active_page reset) was taken as already shown.
    if (sel >= 0 && m_tabctrl->GetItemText(sel) == shown && m_active_page != nullptr && m_active_page->title() == title)
        return;
    for (int item = 0; item < int(m_tabctrl->GetCount()); ++item)
        if (m_tabctrl->GetItemText(item) == shown) {
            BOOST_LOG_TRIVIAL(info) << "per-nozzle process P9: page '" << into_u8(title) << "' shown again (the tab control was on '"
                                    << (sel >= 0 ? into_u8(m_tabctrl->GetItemText(sel)) : std::string("none")) << "')";
            if (item == sel) {
                // Same entry, stale page: select it afresh so the page is activated.
                m_disable_tree_sel_changed_event = true;
                m_tabctrl->Unselect();
                m_disable_tree_sel_changed_event = false;
            }
            m_tabctrl->SelectItem(item);
            return;
        }
}

void Tab::hold_page(const wxString& title)
{
    if (title.IsEmpty())
        return;
    if (m_held_page_depth == 0 || m_held_page.IsEmpty())
        m_held_page = title;
    ++m_held_page_depth;
}

void Tab::release_page()
{
    if (m_held_page_depth <= 0)
        return;
    const wxString title = m_held_page;
    // Never switch pages from here synchronously: release_page() runs inside a field's handler, and showing another page
    // destroys that page's fields under the running callback (owner crash report 2026-11-02). Once the handler and the refreshes
    // it queued are done (two idle passes), put the page back, but only when the refresh left the tab on the page a rebuild
    // falls back to (the first extruder page or the first page): a page the user clicked meanwhile is left alone.
    auto restore = [this, title]() {
        if (!wxGetApp().checked_tab(this) || m_tabctrl == nullptr)
            return;
        const int      sel            = m_tabctrl->GetSelection();
        const wxString shown          = sel >= 0 ? m_tabctrl->GetItemText(sel) : wxString();
        const wxString held           = translate_category(title, m_type);
        const wxString first_extruder = translate_category(wxString::Format(_L("Extruder %d"), 1), m_type);
        if (shown != held && (sel <= 0 || shown == first_extruder || m_active_page == nullptr))
            select_page_by_title(title);
    };
    wxGetApp().CallAfter([this, restore]() {
        if (!wxGetApp().checked_tab(this))
            return;
        restore();
        wxGetApp().CallAfter([this, restore]() {
            if (!wxGetApp().checked_tab(this))
                return;
            restore();
            if (--m_held_page_depth <= 0) {
                m_held_page_depth = 0;
                m_held_page.Clear();
            }
        });
    });
}

//Regerenerate content of the page tree.
void Tab::rebuild_page_tree()
{
    // get label of the currently selected item
    auto sel_item = m_tabctrl->GetSelection();
    // BBS: fix new layout, record last select
    if (sel_item < 0)
        sel_item = m_last_select_item;
    // Per-nozzle process P9: a held page wins when the page list lost its selection (the shown page was erased and is rebuilt).
    // Only then: switching away from a page that is still shown, inside its own field's handler, would destroy that field
    // under the running callback (owner crash report 2026-11-02, Extruder 2 on the H2C).
    const bool     use_held = !m_held_page.IsEmpty() && (m_active_page == nullptr || sel_item < 0);
    const wxString selected = use_held      ? translate_category(m_held_page, m_type) :
                              sel_item >= 0 ? m_tabctrl->GetItemText(sel_item) :
                                              wxString();
    if (!m_held_page.IsEmpty() && (sel_item < 0 || m_tabctrl->GetItemText(sel_item) != selected))
        BOOST_LOG_TRIVIAL(info) << "per-nozzle process P9: page list rebuilt while '" << into_u8(m_held_page) << "' is held; the tab control was on '"
                                << (sel_item >= 0 ? into_u8(m_tabctrl->GetItemText(sel_item)) : std::string("none")) << "'";

    int item = -1;

    // Delete/Append events invoke wxEVT_TAB_SEL_CHANGED event.
    // To avoid redundant clear/activate functions call
    // suppress activate page before page_tree rebuilding
    m_disable_tree_sel_changed_event = true;

    int curr_item = 0;
    for (auto p : m_pages)
    {
        if (!p->get_show())
            continue;
        if (m_tabctrl->GetCount() <= curr_item) {
            m_tabctrl->AppendItem(translate_category(p->title(), m_type), p->iconID());
        } else {
            m_tabctrl->SetItemText(curr_item, translate_category(p->title(), m_type));
        }
        m_tabctrl->SetItemTextColour(curr_item, p->get_item_colour() == m_modified_label_clr ? p->get_item_colour() : StateColor(
                        std::make_pair(0x6B6B6C, (int) StateColor::NotChecked),
                        std::make_pair(p->get_item_colour(), (int) StateColor::Normal)));
        m_tabctrl->SetItemChanges(curr_item, p->m_changed_count);
        const auto own_icon = m_category_icon.find(p->title());
        m_tabctrl->SetItemIcon(curr_item, settings_page_icon(into_u8(p->title()), own_icon != m_category_icon.end() ? own_icon->second : std::string()));
        if (translate_category(p->title(), m_type) == selected)
            item = curr_item;
        curr_item++;
    }
    while (m_tabctrl->GetCount() > curr_item) {
        m_tabctrl->DeleteItem(m_tabctrl->GetCount() - 1);
    }

    // BBS: on mac, root is selected, this fix it
    m_tabctrl->Unselect();
    // BBS: not select on hide tab
    if (item == -1 && m_parent->is_active_and_shown_tab(this)) {
        // this is triggered on first load, so we don't disable the sel change event
        item = m_tabctrl->GetFirstVisibleItem();
    }
    // BBS: fix new layout, record last select
    if (sel_item == m_last_select_item)
        m_last_select_item = item;
    else
        m_last_select_item = NULL;

    // allow activate page before selection of a page_tree item
    m_disable_tree_sel_changed_event = false;
    //BBS: GUI refactor
    if (item >= 0)
    {
        bool ret = update_current_page_in_background(item);
        //if m_active_page is changed in update_current_page_in_background
        //will just update the selected item of the treectrl
         if (m_parent->is_active_and_shown_tab(this)) // FIX: modify state not update
            m_tabctrl->SelectItem(item);
    }
}

void Tab::update_btns_enabling()
{
    // we can delete any preset from the physical printer
    // and any user preset
    const Preset& preset = m_presets->get_edited_preset();
    const bool can_delete = (m_type == Preset::TYPE_PRINTER && m_preset_bundle->physical_printers.has_selection())
                            || (!preset.is_default && !preset.is_system);
    // A hidden button has no room in the sizer until the toolbar is laid out again.
    if (m_btn_delete_preset->Show(can_delete && !m_searching))
        m_top_panel->Layout();
    update_favorite_button();

    //if (m_btn_edit_ph_printer)
    //    m_btn_edit_ph_printer->SetToolTip( m_preset_bundle->physical_printers.has_selection() ?
    //                                       _L("Edit physical printer") : _L("Add physical printer"));
}

Tab::~Tab()
{
    if (m_favorite_subscription)
        FavoriteFilamentsUI::unsubscribe(m_favorite_subscription);
}

void Tab::update_favorite_button()
{
    FavoritePresets::Kind kind;
    if (!m_btn_favorite || !m_presets || !FavoriteFilamentsUI::kind_of(m_type, kind))
        return;
    const bool fav = FavoriteFilamentsUI::is_favorite(m_presets->get_selected_preset());
    m_btn_favorite->SetBitmap_(into_u8(FavoriteFilamentsUI::star_icon_name(fav)));
    m_btn_favorite->SetToolTip(FavoriteFilamentsUI::star_button_tooltip(fav, kind));
}

void Tab::update_preset_choice()
{
    if (m_presets_choice)
        m_presets_choice->update();
    update_btns_enabling();
}

// Called by the UI combo box when the user switches profiles, and also to delete the current profile.
// Select a preset by a name.If !defined(name), then the default preset is selected.
// If the current profile is modified, user is asked to save the changes.
bool Tab::select_preset(std::string preset_name, bool delete_current /*=false*/, const std::string& last_selected_ph_printer_name/* =""*/, bool force_select)
{
    BOOST_LOG_TRIVIAL(info) << boost::format("select preset, name %1%, delete_current %2%")
        %preset_name %delete_current;
    // Per-nozzle process P8: another printer brings its own tools; the Process tab shows the Plate again first, so the
    // printer switch sees (and may replace) the plate's process.
    if (m_type == Preset::TYPE_PRINTER)
        if (auto* print_tab = dynamic_cast<TabPrint*>(wxGetApp().get_tab(Preset::TYPE_PRINT)))
            print_tab->show_tool(-1);
    if (preset_name.empty()) {
        if (delete_current) {
            // Find an alternate preset to be selected after the current preset is deleted.
            const std::deque<Preset> &presets 		= m_presets->get_presets();
            size_t    				  idx_current   = m_presets->get_idx_selected();
            // Find the next visible preset.
            size_t 				      idx_new       = idx_current + 1;
            if (idx_new < presets.size())
                for (; idx_new < presets.size() && ! presets[idx_new].is_visible; ++ idx_new) ;
            if (idx_new == presets.size())
                for (idx_new = idx_current - 1; idx_new > 0 && ! presets[idx_new].is_visible; -- idx_new);
            preset_name = presets[idx_new].name;
            BOOST_LOG_TRIVIAL(info) << boost::format("cause by delete current ,choose the next visible, idx %1%, name %2%")
                                        %idx_new %preset_name;
        } else {
            //BBS select first visible item first
            const std::deque<Preset> &presets 		= this->m_presets->get_presets();
            size_t 				      idx_new = 0;
            if (idx_new < presets.size())
                for (; idx_new < presets.size() && ! presets[idx_new].is_visible; ++ idx_new) ;
            preset_name = presets[idx_new].name;
            if (idx_new == presets.size()) {
                // If no name is provided, select the "-- default --" preset.
                preset_name = m_presets->default_preset().name;
            }
            BOOST_LOG_TRIVIAL(info) << boost::format("not cause by delete current ,choose the first visible, idx %1%, name %2%")
                                        %idx_new %preset_name;
        }
    }
    //BBS: add project embedded preset logic and refine is_external
    assert(! delete_current || (m_presets->get_edited_preset().name != preset_name && (m_presets->get_edited_preset().is_user() || m_presets->get_edited_preset().is_project_embedded)));
    //assert(! delete_current || (m_presets->get_edited_preset().name != preset_name && m_presets->get_edited_preset().is_user()));
    bool current_dirty = ! delete_current && m_presets->current_is_dirty();
    bool print_tab     = m_presets->type() == Preset::TYPE_PRINT || m_presets->type() == Preset::TYPE_SLA_PRINT;
    bool printer_tab   = m_presets->type() == Preset::TYPE_PRINTER;
    bool canceled      = false;
    bool no_transfer = false;
    bool technology_changed = false;
    // Ultra: FFF -> FFF printer switch carries the process settings (PresetBundle::apply_print_settings_carry).
    bool               carry_process = false;
    PrintSettingsCarry print_settings_carry;
    m_carry_notes.clear();
    m_dependent_tabs.clear();
    if ((m_presets->type() == Preset::TYPE_FILAMENT) && !preset_name.empty())
    {
        Preset *to_be_selected = m_presets->find_preset(preset_name, false, true);
        if (to_be_selected) {
            std::string current_type, to_select_type;
            ConfigOptionStrings* cur_opt = dynamic_cast <ConfigOptionStrings *>(m_presets->get_edited_preset().config.option("filament_type"));
            ConfigOptionStrings* to_select_opt = dynamic_cast <ConfigOptionStrings *>(to_be_selected->config.option("filament_type"));
            if (cur_opt && (cur_opt->values.size() > 0)) {
                current_type =  cur_opt->values[0];
            }
            if (to_select_opt && (to_select_opt->values.size() > 0)) {
                to_select_type =  to_select_opt->values[0];
            }
            if (current_type != to_select_type)
                no_transfer = true;
        }
    }
    else if (printer_tab)
        no_transfer = true;
    // force_select must short-circuit BEFORE may_discard_current_dirty_preset: that call
    // SHOWS the transfer/discard dialog, and a forced selection must stay silent.
    if (current_dirty && !force_select && ! may_discard_current_dirty_preset(nullptr, preset_name, no_transfer)) {
        canceled = true;
        BOOST_LOG_TRIVIAL(info) << boost::format("current dirty and cancelled");
    } else if (print_tab) {
        // Before switching the print profile to a new one, verify, whether the currently active filament or SLA material
        // are compatible with the new print.
        // If it is not compatible and the current filament or SLA material are dirty, let user decide
        // whether to discard the changes or keep the current print selection.
        PresetWithVendorProfile printer_profile = m_preset_bundle->printers.get_edited_preset_with_vendor_profile();
        PrinterTechnology  printer_technology = printer_profile.preset.printer_technology();
        PresetCollection  &dependent = (printer_technology == ptFFF) ? m_preset_bundle->filaments : m_preset_bundle->sla_materials;
        bool 			   old_preset_dirty = dependent.current_is_dirty();
        bool 			   new_preset_compatible = is_compatible_with_print(dependent.get_edited_preset_with_vendor_profile(),
        	m_presets->get_preset_with_vendor_profile(*m_presets->find_preset(preset_name, true)), printer_profile);
        if (! canceled)
            canceled = old_preset_dirty && !force_select && ! may_discard_current_dirty_preset(&dependent, preset_name) && ! new_preset_compatible;
        if (! canceled) {
            // The preset will be switched to a different, compatible preset, or the '-- default --'.
            m_dependent_tabs.emplace_back((printer_technology == ptFFF) ? Preset::Type::TYPE_FILAMENT : Preset::Type::TYPE_SLA_MATERIAL);
            if (old_preset_dirty && ! new_preset_compatible)
                dependent.discard_current_changes();
        }
        BOOST_LOG_TRIVIAL(info) << boost::format("select process, new_preset_compatible %1%, old_preset_dirty %2%, cancelled %3%")
            %new_preset_compatible %old_preset_dirty % canceled;
    } else if (printer_tab) {
        // Before switching the printer to a new one, verify, whether the currently active print and filament
        // are compatible with the new printer.
        // If they are not compatible and the current print or filament are dirty, let user decide
        // whether to discard the changes or keep the current printer selection.
        //
        // With the introduction of the SLA printer types, we need to support switching between
        // the FFF and SLA printers.
        const Preset 		&new_printer_preset     = *m_presets->find_preset(preset_name, true);
		const PresetWithVendorProfile new_printer_preset_with_vendor_profile = m_presets->get_preset_with_vendor_profile(new_printer_preset);
        PrinterTechnology    old_printer_technology = m_presets->get_edited_preset().printer_technology();
        PrinterTechnology    new_printer_technology = new_printer_preset.printer_technology();
        if (new_printer_technology == ptSLA && old_printer_technology == ptFFF && !wxGetApp().may_switch_to_SLA_preset(_omitL("New printer preset selected")))
            canceled = true;
        else {
            struct PresetUpdate {
                Preset::Type         tab_type;
                PresetCollection 	*presets;
                PrinterTechnology    technology;
                bool    	         old_preset_dirty;
                bool         	     new_preset_compatible;
            };
            std::vector<PresetUpdate> updates = {
                { Preset::Type::TYPE_PRINT,         &m_preset_bundle->prints,       ptFFF },
                //{ Preset::Type::TYPE_SLA_PRINT,     &m_preset_bundle->sla_prints,   ptSLA },
                { Preset::Type::TYPE_FILAMENT,      &m_preset_bundle->filaments,    ptFFF },
                //{ Preset::Type::TYPE_SLA_MATERIAL,  &m_preset_bundle->sla_materials,ptSLA }
            };
            // Ultra: on an FFF -> FFF switch the process settings (modifications included) are carried
            // onto whatever process preset the new printer ends up with, so the process preset needs
            // neither the transfer/discard dialog nor a discard here. Snapshot it before anything changes.
            carry_process = old_printer_technology == ptFFF && new_printer_technology == ptFFF;
            if (carry_process)
                print_settings_carry = m_preset_bundle->capture_print_settings_carry();
            for (PresetUpdate &pu : updates) {
                pu.old_preset_dirty = (old_printer_technology == pu.technology) && pu.presets->current_is_dirty() &&
                                      !(carry_process && pu.tab_type == Preset::Type::TYPE_PRINT);
                pu.new_preset_compatible = (new_printer_technology == pu.technology) && is_compatible_with_printer(pu.presets->get_edited_preset_with_vendor_profile(), new_printer_preset_with_vendor_profile);
                if (!canceled)
                    canceled = pu.old_preset_dirty && !force_select && !may_discard_current_dirty_preset(pu.presets, preset_name) && !pu.new_preset_compatible;
            }
            if (!canceled) {
                for (PresetUpdate &pu : updates) {
                    // The preset will be switched to a different, compatible preset, or the '-- default --'.
                    if (pu.technology == new_printer_technology)
                        m_dependent_tabs.emplace_back(pu.tab_type);
                    if (pu.old_preset_dirty && !pu.new_preset_compatible)
                        pu.presets->discard_current_changes();
                }
            }
        }
        if (! canceled)
        	technology_changed = old_printer_technology != new_printer_technology;

        BOOST_LOG_TRIVIAL(info) << boost::format("select machine, technology_changed %1%, canceled %2%")
                %technology_changed  % canceled;
    }

    BOOST_LOG_TRIVIAL(info) << boost::format("before delete action, canceled %1%, delete_current %2%") %canceled %delete_current;
    bool        delete_third_printer = false;
    std::deque<Preset> filament_presets;
    std::deque<Preset> process_presets;
    if (! canceled && delete_current) {
        // Delete the file and select some other reasonable preset.
        // It does not matter which preset will be made active as the preset will be re-selected from the preset_name variable.
        // The 'external' presets will only be removed from the preset list, their files will not be deleted.
        try {
            //BBS delete preset
            Preset &current_preset = m_presets->get_selected_preset();

            // Obtain compatible filament and process presets for printers
            if (m_preset_bundle && m_presets->get_preset_base(current_preset) == &current_preset && printer_tab && !current_preset.is_system) {
                delete_third_printer = true;
                // Only the user presets made for this printer alone go with it: not the vendor's presets, nor
                // the person's presets shared with other printers or made for every printer.
                auto collect = [&current_preset](PresetCollection &presets, std::deque<Preset> &collected) {
                    for (const Preset *preset : presets.get_user_presets_for_printer(current_preset.name)) {
                        if (preset->inherits() != "")
                            collected.push_front(*preset);
                        else
                            collected.push_back(*preset);
                        if (!preset->setting_id.empty()) { presets.set_sync_info_and_save(preset->name, preset->setting_id, "delete", 0); }
                    }
                };
                collect(m_preset_bundle->filaments, filament_presets);
                collect(m_preset_bundle->prints, process_presets);
            }
            if (!current_preset.setting_id.empty()) {
                m_presets->set_sync_info_and_save(current_preset.name, current_preset.setting_id, "delete", 0);
                wxGetApp().delete_preset_from_cloud(current_preset.setting_id);
            }
            BOOST_LOG_TRIVIAL(info) << "delete preset = " << current_preset.name << ", setting_id = " << current_preset.setting_id;
            BOOST_LOG_TRIVIAL(info) << boost::format("will delete current preset...");
            m_presets->delete_current_preset();
        } catch (const std::exception & ex) {
            //FIXME add some error reporting!
            canceled = true;
            BOOST_LOG_TRIVIAL(info) << boost::format("found exception when delete: %1%") %ex.what();
        }
    }

    if (canceled) {
        BOOST_LOG_TRIVIAL(info) << boost::format("canceled delete, update ui...");
        if (m_type == Preset::TYPE_PRINTER) {
            if (!last_selected_ph_printer_name.empty() &&
                m_presets->get_edited_preset().name == PhysicalPrinter::get_preset_name(last_selected_ph_printer_name)) {
                // If preset selection was canceled and previously was selected physical printer, we should select it back
                m_preset_bundle->physical_printers.select_printer(last_selected_ph_printer_name);
            }
            if (m_preset_bundle->physical_printers.has_selection()) {
                // If preset selection was canceled and physical printer was selected
                // we must disable selection marker for the physical printers
                m_preset_bundle->physical_printers.unselect_printer();
            }
        }

        update_tab_ui();

        // Trigger the on_presets_changed event so that we also restore the previous value in the plater selector,
        // if this action was initiated from the plater.
        on_presets_changed();
    } else {
        BOOST_LOG_TRIVIAL(info) << boost::format("successfully delete, will update compatibility");
        if (current_dirty)
            m_presets->discard_current_changes();

        const bool is_selected = m_presets->select_preset_by_name(preset_name, false) || delete_current;
        assert(m_presets->get_edited_preset().name == preset_name || ! is_selected);
        // Mark the print & filament enabled if they are compatible with the currently selected preset.
        // The following method should not discard changes of current print or filament presets on change of a printer profile,
        // if they are compatible with the current printer.
        auto update_compatible_type = [delete_current](bool technology_changed, bool on_page, bool show_incompatible_presets) {
        	return (delete_current || technology_changed) ? PresetSelectCompatibleType::Always :
        	       on_page                                ? PresetSelectCompatibleType::Never  :
        	       show_incompatible_presets              ? PresetSelectCompatibleType::OnlyIfWasCompatible : PresetSelectCompatibleType::Always;
        };
        // Owner report 2026-12-09: the filaments ahead of a printer switch, to say which ones only had the generic "@System" left.
        const std::vector<std::string> filaments_before_switch = printer_tab ? m_preset_bundle->filament_presets : std::vector<std::string>();
        if (current_dirty || delete_current || print_tab || printer_tab)
            m_preset_bundle->update_compatible(
            	update_compatible_type(technology_changed, print_tab,   (print_tab ? this : wxGetApp().get_tab(Preset::TYPE_PRINT))->m_show_incompatible_presets),
            	update_compatible_type(technology_changed, false, 		wxGetApp().get_tab(Preset::TYPE_FILAMENT)->m_show_incompatible_presets));
        // Initialize the UI from the current preset.
        if (printer_tab)
            static_cast<TabPrinter*>(this)->update_pages();

        if (! is_selected && printer_tab)
        {
            /* There is a case, when :
             * after Config Wizard applying we try to select previously selected preset, but
             * in a current configuration this one:
             *  1. doesn't exist now,
             *  2. have another printer_technology
             * So, it is necessary to update list of dependent tabs
             * to the corresponding printer_technology
             */
            const PrinterTechnology printer_technology = m_presets->get_edited_preset().printer_technology();
            if (printer_technology == ptFFF && m_dependent_tabs.front() != Preset::Type::TYPE_PRINT)
                m_dependent_tabs = { Preset::Type::TYPE_PRINT, Preset::Type::TYPE_FILAMENT };
            else if (printer_technology == ptSLA && m_dependent_tabs.front() != Preset::Type::TYPE_SLA_PRINT)
                m_dependent_tabs = { Preset::Type::TYPE_SLA_PRINT, Preset::Type::TYPE_SLA_MATERIAL };
        }

        // check if there is something in the cache to move to the new selected preset
        apply_config_from_cache();

        // Orca: update presets for the selected printer
        if (m_type == Preset::TYPE_PRINTER && wxGetApp().app_config->get_bool("remember_printer_config")) {
            // Ultra: preserve the current project's filament colours across EVERY printer switch.
            // The stock/fork default (update_selections) restores the target printer's OWN
            // AppConfig-remembered filaments, clobbering the project's colours. This was gated to
            // "Snapmaker U1", then also to multi-nozzle machines; broadened to all printers so no
            // switch drops project colours. (Per-printer colour memory yields to the active project.)
            {
                DynamicPrintConfig& projectConfig = m_preset_bundle->project_config;
                std::vector<std::string> oldFilamentColors = wxGetApp().plater()->get_extruder_colors_from_plater_config(nullptr, false);
                std::vector<std::string> oldFilamentMultiColors;
                std::vector<int> oldFilamentColourModes;
                if (ConfigOptionStrings* multiColors = projectConfig.option<ConfigOptionStrings>("filament_multi_colors"))
                    oldFilamentMultiColors = multiColors->values;
                if (ConfigOptionInts* modes = projectConfig.option<ConfigOptionInts>("filament_colour_mode"))
                    oldFilamentColourModes = modes->values;

                std::vector<std::string> oldFilamentPresets = m_preset_bundle->filament_presets;
                const size_t oldFilamentCount = oldFilamentPresets.size();
                oldFilamentColors.resize(oldFilamentCount, "#26A69A");
                oldFilamentMultiColors.resize(oldFilamentCount);
                oldFilamentColourModes.resize(oldFilamentCount, 0);
                for (size_t i = 0; i < oldFilamentCount; ++i)
                {
                    if (oldFilamentColors[i].empty())
                        oldFilamentColors[i] = "#26A69A";
                    if (oldFilamentMultiColors[i].empty())
                        oldFilamentMultiColors[i] = oldFilamentColors[i];
                    oldFilamentColourModes[i] = oldFilamentColourModes[i] == 1 ? 1 : 0;
                }

                // Snapmaker #805: update_selections() restores the target printer's saved flush
                // matrix (often 1x1 after a single-filament nozzle variant). Filament presets and
                // colours are then carried back, leaving N filaments paired with a 1x1 matrix.
                // auto_calc_flushing_volumes writes matrix[row * n + id] past that buffer.
                std::vector<double> oldFlushVolumesMatrix;
                std::vector<double> oldFlushVolumesVector;
                if (const ConfigOptionFloats *flushMatrix = projectConfig.option<ConfigOptionFloats>("flush_volumes_matrix"))
                    oldFlushVolumesMatrix = flushMatrix->values;
                if (const ConfigOptionFloats *flushVector = projectConfig.option<ConfigOptionFloats>("flush_volumes_vector"))
                    oldFlushVolumesVector = flushVector->values;

                // Multi-colour P1: update_selections() re-sizes the slots to the target printer's count,
                // so the visual-only keys (split / angle / twist) are kept like filament_multi_colors.
                const DynamicPrintConfig oldVisualOnly = visual_only_snapshot(projectConfig);

                m_preset_bundle->update_selections(*wxGetApp().app_config);

                m_preset_bundle->filament_presets = oldFilamentPresets;

                projectConfig.option<ConfigOptionStrings>("filament_colour")->values = oldFilamentColors;
                projectConfig.option<ConfigOptionStrings>("filament_multi_colors", true)->values = oldFilamentMultiColors;
                projectConfig.option<ConfigOptionInts>("filament_colour_mode", true)->values = oldFilamentColourModes;
                visual_only_restore(projectConfig, oldVisualOnly, oldFilamentCount);

                if (ConfigOptionFloats *flushMatrix = projectConfig.option<ConfigOptionFloats>("flush_volumes_matrix"))
                    flushMatrix->values = oldFlushVolumesMatrix;
                if (ConfigOptionFloats *flushVector = projectConfig.option<ConfigOptionFloats>("flush_volumes_vector"))
                    flushVector->values = oldFlushVolumesVector;

                std::vector<std::string> filamentColourModeStrings;
                filamentColourModeStrings.reserve(oldFilamentColourModes.size());
                for (int mode : oldFilamentColourModes)
                    filamentColourModeStrings.emplace_back(mode == 1 ? "1" : "0");
                const std::string filamentColors = boost::algorithm::join(oldFilamentColors, ",");
                const std::string filamentMultiColors = boost::algorithm::join(oldFilamentMultiColors, ",");
                const std::string filamentColourModes = boost::algorithm::join(filamentColourModeStrings, ",");
                wxGetApp().app_config->set_printer_setting(preset_name, "filament_colors", filamentColors);
                wxGetApp().app_config->set_printer_setting(preset_name, "filament_multi_colors", filamentMultiColors);
                wxGetApp().app_config->set_printer_setting(preset_name, "filament_colour_mode", filamentColourModes);

                wxGetApp().plater()->sidebar().on_filaments_change(m_preset_bundle->filament_presets.size());
            }
        }

        // Owner report 2026-12-09: a filament the new printer has no profile of its own for falls back to the generic
        // library "@System" one, which is usually less tuned. Say so instead of switching silently.
        if (printer_tab && !filaments_before_switch.empty()) {
            const std::vector<PresetBundle::FilamentGenericFallback> fallbacks = m_preset_bundle->filament_generic_fallbacks(filaments_before_switch);
            const std::string printer_name = m_presets->get_edited_preset().name;
            for (const PresetBundle::FilamentGenericFallback &fb : fallbacks)
                m_carry_notes.emplace_back((boost::format(_u8L("Filament %1% now uses the generic \"%2%\": there is no profile of it for %3%.")) %
                                            (fb.slot + 1) % fb.to % printer_name).str());
        }

        // Ultra: carry the previous process settings onto the process preset the new printer ended
        // up with. The preset the carried values came from (A in A -> B -> A), or the one last used
        // on this printer, wins over the auto-match and the remembered one (update_selections above,
        // which is why this runs last) when it is compatible. Carried values stay dirty, so each one
        // can be reverted and "discard all" restores the selected profile exactly.
        if (carry_process && m_type == Preset::TYPE_PRINTER) {
            m_preset_bundle->select_print_carry_target(print_settings_carry);
            const std::vector<std::string> carried = m_preset_bundle->apply_print_settings_carry(print_settings_carry);
            if (!carried.empty()) {
                const auto *new_nozzles = dynamic_cast<const ConfigOptionFloats *>(
                    m_preset_bundle->printers.get_edited_preset().config.option("nozzle_diameter"));
                const bool same_nozzle_size = new_nozzles != nullptr &&
                                              print_carry_same_nozzle_size(print_settings_carry.nozzle_diameters, new_nozzles->values);
                std::string note = carried.size() == 1 ?
                    (boost::format(_u8L("Kept 1 process setting from \"%1%\" (revertable).")) % print_settings_carry.from_preset).str() :
                    (boost::format(_u8L("Kept %1% process settings from \"%2%\" (revertable).")) % carried.size() % print_settings_carry.from_preset).str();
                if (!same_nozzle_size)
                    note += " " + _u8L("Line widths and layer heights follow the new nozzle size.");
                m_carry_notes.insert(m_carry_notes.begin(), note);
            }
        }
        // Edge: the flush multiplier is per printer; a switch takes the new printer's (not while a project loads,
        // which keeps the multiplier saved in it).
        if (m_type == Preset::TYPE_PRINTER) {
            Plater *plater = wxGetApp().plater();
            if (plater == nullptr || !plater->is_loading_project())
                m_preset_bundle->apply_printer_flush_multiplier(*wxGetApp().app_config);
        }
        load_current_preset();

        // Orca #15916: wait for the settings dialog to close; its edits are still provisional.
        if (printer_tab && is_selected) {
            Plater *plater = wxGetApp().plater();
            ParamsDialog *dialog = wxGetApp().params_dialog();
            if (plater && !plater->is_loading_project() &&
                (!dialog || !dialog->IsShown()))
                plater->normalize_bed_types(false);
        }

        EDGE_LIFECYCLE_FIRE(LifecycleEvent::PresetSelected,
            ctx.name = preset_name;
            ctx.code = LifecycleEvtCode::Ok;
            switch (m_type) {
            case Preset::TYPE_PRINT:        ctx.msg = "print"; break;
            case Preset::TYPE_SLA_PRINT:    ctx.msg = "sla_print"; break;
            case Preset::TYPE_FILAMENT:     ctx.msg = "filament"; break;
            case Preset::TYPE_SLA_MATERIAL: ctx.msg = "sla_material"; break;
            case Preset::TYPE_PRINTER:      ctx.msg = "printer"; break;
            default: break;
            });

        // Ultra: switching to a printer re-pulls that printer's newest Bambu Studio user presets.
        // Deferred so it runs after this switch settles. sync_bambu_user_presets only lists the Bambu
        // Studio folder here (no reads) and returns when nothing changed since the last clean sync;
        // otherwise the mirror runs on a worker thread and the UI reloads only when files were copied.
        if (m_type == Preset::TYPE_PRINTER)
            wxGetApp().CallAfter([]() { wxGetApp().sync_bambu_user_presets(false); });

        if (delete_third_printer) {
            wxGetApp().CallAfter([filament_presets, process_presets]() {
                PresetBundle *preset_bundle     = wxGetApp().preset_bundle;
                std::string   old_filament_name = preset_bundle->filaments.get_edited_preset().name;
                std::string   old_process_name  = preset_bundle->prints.get_edited_preset().name;

                for (const Preset &preset : filament_presets) {
                    if (!preset.setting_id.empty()) {
                        wxGetApp().delete_preset_from_cloud(preset.setting_id);
                    }
                    BOOST_LOG_TRIVIAL(info) << "delete filament preset = " << preset.name << ", setting_id = " << preset.setting_id;
                    preset_bundle->filaments.delete_preset(preset.name);
                }

                for (const Preset &preset : process_presets) {
                    if (!preset.setting_id.empty()) {
                        wxGetApp().delete_preset_from_cloud(preset.setting_id);
                    }
                    BOOST_LOG_TRIVIAL(info) << "delete print preset = " << preset.name << ", setting_id = " << preset.setting_id;
                    preset_bundle->prints.delete_preset(preset.name);
                }

                preset_bundle->update_compatible(PresetSelectCompatibleType::Always);
                preset_bundle->filaments.select_preset_by_name(old_filament_name, true);
                preset_bundle->prints.select_preset_by_name(old_process_name, true);
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " old filament name is:" << old_filament_name << " old process name is: " << old_process_name;

            });
        }

        // Trigger the on_presets_changed event to apply cached config for dependent tabs
        on_presets_changed();

        // Snapmaker #769: refresh the sidebar nozzle UI after a printer preset switch. Entries that do not
        // go through the sidebar (Machine Settings combo, preset deletion, UnsavedChangesDialog transfer,
        // physical printer linkage) only reach Tab::select_preset. FFF only: SLA has no nozzle_diameter.
        if (m_type == Preset::TYPE_PRINTER && m_presets->get_edited_preset().printer_technology() == ptFFF) {
            // plater_ can dangle during recreate_GUI teardown, so check it and hold the sidebar weakly:
            // a destroyed Sidebar (shutdown or GUI recreation) yields null.
            if (Plater* plater = wxGetApp().plater()) {
                wxWeakRef<Sidebar> weak_sidebar = &plater->sidebar();
                wxTheApp->CallAfter([weak_sidebar]() {
                    if (Sidebar* sidebar = weak_sidebar.get())
                        sidebar->update_nozzle_settings();
                });
            }
        }
    }

    // Ultra: one short notification per switch for everything that was carried over.
    if (canceled)
        m_carry_notes.clear();
    else
        show_carry_notification();

    if (technology_changed)
        wxGetApp().mainframe->technology_changed();
    if (!canceled && m_presets->type() == Preset::TYPE_FILAMENT)
        validate_filament_hot_bed_nozzle_relation(parent());
    BOOST_LOG_TRIVIAL(info) << boost::format("select preset, exit");

    // First-time Bambu printer setup notice: a printer picked by hand (not a project load or a remote switch).
    if (!canceled && !force_select && m_presets->type() == Preset::TYPE_PRINTER)
        BambuSetupNoticeDialog::on_printer_preset_selected();

    return !canceled;
}

// Ultra: show what the current select_preset() carried over (printer-switch process carry and/or
// auto-transferred modifications) as one short, fading notification.
void Tab::show_carry_notification()
{
    if (m_carry_notes.empty())
        return;
    std::string text;
    for (const std::string &note : m_carry_notes) {
        if (!text.empty())
            text += "\n";
        text += note;
    }
    m_carry_notes.clear();
    BOOST_LOG_TRIVIAL(info) << "Settings carried on preset switch: " << text;
    Plater *plater = wxGetApp().plater();
    if (plater == nullptr)
        return;
    if (NotificationManager *nm = plater->get_notification_manager()) {
        nm->close_notification_of_type(NotificationType::PresetSettingsCarried);
        nm->push_notification(NotificationType::PresetSettingsCarried, NotificationManager::NotificationLevel::RegularNotificationLevel, text);
    }
}

// If the current preset is dirty, the user is asked whether the changes may be discarded.
// if the current preset was not dirty, or the user agreed to discard the changes, 1 is returned.
bool Tab::may_discard_current_dirty_preset(PresetCollection* presets /*= nullptr*/, const std::string& new_printer_name /*= ""*/, bool no_transfer)
{
    if (presets == nullptr) presets = m_presets;

    UnsavedChangesDialog dlg(m_type, presets, new_printer_name, no_transfer);

    // Ultra: if there are no actionable diff rows (phantom dirtiness — e.g. switching
    // printers where the 3mf/profile changed only non-displayable settings), don't show an
    // empty "Transfer or discard changes" dialog; silently discard and proceed.
    if (dlg.getUpdateItemCount() == 0)
        return true;

    if (dlg.ShowModal() == wxID_CANCEL)
        return false;

    if (dlg.save_preset())  // save selected changes
    {
        const std::vector<std::string>& unselected_options = dlg.get_unselected_options(presets->type());
        const std::string& name = dlg.get_preset_name();
        //BBS: add project embedded preset relate logic
        bool save_to_project = dlg.get_save_to_project_option();
        const ProjectPresetPrinters project_printers = dlg.get_project_printers_option();

        if (m_type == presets->type()) // save changes for the current preset from this tab
        {
            // revert unselected options to the old values
            presets->get_edited_preset().config.apply_only(presets->get_selected_preset().config, unselected_options);
            //BBS: add project embedded preset relate logic
            save_preset(name, false, save_to_project, false, "", project_printers);
            //save_preset(name);
        }
        else
        {
            //BBS: add project embedded preset relate logic
            m_preset_bundle->save_changes_for_preset(name, presets->type(), unselected_options, save_to_project, project_printers);
            //m_preset_bundle->save_changes_for_preset(name, presets->type(), unselected_options);

            // If filament preset is saved for multi-material printer preset,
            // there are cases when filament comboboxs are updated for old (non-modified) colors,
            // but in full_config a filament_colors option aren't.
            if (presets->type() == Preset::TYPE_FILAMENT && wxGetApp().extruders_edited_cnt() > 1)
                wxGetApp().plater()->force_filament_colors_update();
        }
    }
    else if (dlg.transfer_changes()) // move selected changes
    {
        std::vector<std::string> selected_options = dlg.get_selected_options();
        // Owner report 2026-12-01: another process is picked for its own layer height; an edited one is not carried over.
        if (m_type == Preset::TYPE_PRINT && presets->type() == Preset::TYPE_PRINT)
            selected_options.erase(std::remove_if(selected_options.begin(), selected_options.end(),
                                                  [](const std::string &opt) { return !process_switch_carries_option(opt); }),
                                   selected_options.end());
        if (m_type == presets->type()) // move changes for the current preset from this tab
        {
            if (m_type == Preset::TYPE_PRINTER) {
                auto it = std::find(selected_options.begin(), selected_options.end(), "extruders_count");
                if (it != selected_options.end()) {
                    // erase "extruders_count" option from the list
                    selected_options.erase(it);
                    // cache the extruders count
                    static_cast<TabPrinter*>(this)->cache_extruder_cnt();
                }
            }

            // copy selected options to the cache from edited preset
            cache_config_diff(selected_options);
        }
        else
            wxGetApp().get_tab(presets->type())->cache_config_diff(selected_options);

        // Ultra: the transfer happens without asking (UnsavedChangesDialog::ShowModal), so say
        // what was kept; select_preset() shows it once the switch is done.
        std::set<std::string> kept_keys;
        for (const std::string &opt : selected_options)
            kept_keys.insert(opt.substr(0, opt.find('#')));
        if (!kept_keys.empty()) {
            const std::string from = presets->get_edited_preset().name;
            const size_t      n    = kept_keys.size();
            std::string       note;
            if (presets->type() == Preset::TYPE_PRINT)
                note = n == 1 ? (boost::format(_u8L("Kept 1 modified process setting from \"%1%\" (revertable).")) % from).str() :
                                (boost::format(_u8L("Kept %1% modified process settings from \"%2%\" (revertable).")) % n % from).str();
            else if (presets->type() == Preset::TYPE_FILAMENT)
                note = n == 1 ? (boost::format(_u8L("Kept 1 modified filament setting from \"%1%\" (revertable).")) % from).str() :
                                (boost::format(_u8L("Kept %1% modified filament settings from \"%2%\" (revertable).")) % n % from).str();
            else
                note = (boost::format(_u8L("Kept %1% modified settings from \"%2%\" (revertable).")) % n % from).str();
            m_carry_notes.emplace_back(std::move(note));
        }
    }

    return true;
}

void Tab::clear_pages()
{
    // invalidated highlighter, if any exists
    m_highlighter.invalidate();
    m_parent->show_page_header(false);
    // clear pages from the controlls
    for (auto p : m_pages)
        p->clear();
    //BBS: clear page in Parent
    //m_page_sizer->Clear(true);
    m_parent->clear_page();

    // nulling pointers
    m_parent_preset_description_line = nullptr;
    m_detach_preset_btn = nullptr;

    m_compatible_printers.checkbox  = nullptr;
    m_compatible_printers.btn       = nullptr;

    m_compatible_prints.checkbox    = nullptr;
    m_compatible_prints.btn         = nullptr;
}

//BBS: GUI refactor: unselect current item
void Tab::unselect_tree_item()
{
    m_last_select_item = m_tabctrl->GetSelection();
    m_tabctrl->Unselect();
    m_active_page = nullptr;
}

// BBS: open/close this tab
void Tab::set_expanded(bool value)
{
    if (value) {
        if (m_presets_choice)
            m_main_sizer->Show(m_presets_choice);
        m_main_sizer->Show(m_tabctrl, m_page_strip_shown);
    }
    else {
        m_active_page = NULL;
        if (m_presets_choice)
            m_main_sizer->Hide(m_presets_choice);
        m_main_sizer->Hide(m_tabctrl);
    }
}

void Tab::show_page_strip(bool show)
{
    m_page_strip_shown = show;
    m_main_sizer->Show(m_tabctrl, show);
    m_main_sizer->Layout();
}

// BBS: new layout
void Tab::restore_last_select_item()
{
    auto item = m_last_select_item;
    if (item == -1)
        item = m_tabctrl->GetFirstVisibleItem();
    m_tabctrl->SelectItem(item);
}

void Tab::update_description_lines()
{
    if (m_active_page && m_active_page->title() == "Dependencies" && m_parent_preset_description_line)
        update_preset_description_line();
}

void Tab::activate_selected_page(std::function<void()> throw_if_canceled)
{
    if (!m_active_page)
        return;

    // The page is rebuilt: lines reset to the system value since the last build may go now.
    refresh_view_printer_flag();
    m_view_exceptions = compute_view_exceptions();
    m_view_unsaved    = compute_view_unsaved();
    m_active_page->activate(view_filter(), throw_if_canceled);
    update_changed_ui();
    update_description_lines();
    if (m_active_page && !(m_active_page->title() == "Dependencies"))
        toggle_options();
    m_active_page->update_visibility(view_filter(), true); // for taggle line
    update_flow_variant_view_visibility();
    update_extruder_sync_button();
}

//BBS: GUI refactor
bool Tab::update_current_page_in_background(int& item)
{
    Page* page = nullptr;

    const auto selection = item >= 0 ? m_tabctrl->GetItemText(item) : "";
    for (auto p : m_pages)
        if (translate_category(p->title(), m_type) == selection)
        {
            page = p.get();
            break;
        }

    if (page == nullptr || m_active_page == page)
        return false;

    bool active_tab = false;
    if (wxGetApp().mainframe != nullptr && wxGetApp().mainframe->is_active_and_shown_tab(m_parent))
        active_tab = true;

    if (!active_tab || (!m_parent->is_active_and_shown_tab((wxPanel*)this)))
    {
        m_is_nonsys_values = page->m_is_nonsys_values;
        m_is_modified_values = page->m_is_modified_values;
        // BBS: not need active
        // m_active_page = page;

        // invalidated highlighter, if any exists
        m_highlighter.invalidate();

        // clear pages from the controlls
        // BBS: fix after new layout, clear page in backgroud
        for (auto p : m_pages)
            p->clear();
        if (m_parent->is_active_and_shown_tab((wxPanel*)this))
            m_parent->clear_page();

        update_undo_buttons();

        // BBS: this is not used, because we not SelectItem in background
        //todo: update selected item of tree_ctrl
        // wxTreeItemData item_data;
        // m_tabctrl->SetItemData(item, &item_data);

        return false;
    }

    return true;
}

//BBS: GUI refactor
bool Tab::tree_sel_change_delayed(wxCommandEvent& event)
{
    // The issue apparently manifests when Show()ing a window with overlay scrollbars while the UI is frozen. For this reason,
    // we will Thaw the UI prematurely on Linux. This means destroing the no_updates object prematurely.
#ifdef __linux__
    std::unique_ptr<wxWindowUpdateLocker> no_updates(new wxWindowUpdateLocker(this));
#else
    /* On Windows we use DoubleBuffering during rendering,
     * so on Window is no needed to call a Freeze/Thaw functions.
     * But under OSX (builds compiled with MacOSX10.14.sdk) wxStaticBitmap rendering is broken without Freeze/Thaw call.
     */
//#ifdef __WXOSX__  // Use Freeze/Thaw to avoid flickering during clear/activate new page
//    wxWindowUpdateLocker noUpdates(this);
//#endif
#endif

    //BBS: GUI refactor
    Page* page = nullptr;
    const auto sel_item = m_tabctrl->GetSelection();
    //OutputDebugStringA("tree_sel_change_delayed ");
    //OutputDebugStringA(m_title.c_str());
    const auto selection = sel_item >= 0 ? m_tabctrl->GetItemText(sel_item) : "";
    //OutputDebugString(selection);
    //OutputDebugStringA("\n");
    for (auto p : m_pages)
        if (translate_category(p->title(), m_type) == selection)
        {
            page = p.get();
            m_is_nonsys_values = page->m_is_nonsys_values;
            m_is_modified_values = page->m_is_modified_values;
            break;
        }

    //BBS: GUI refactor
    if (page == nullptr)
    {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format("can not find page with current selection %1%\n") % selection;
        return false;
    }
    void* item_data = m_tabctrl->GetItemData(sel_item);
    if (item_data)
    {
        //from update_current_page_in_background in not active tab
        m_tabctrl->SetItemData(sel_item, NULL);
        return false;
    }

    // A section that a jump to a setting opened folds again with the next page.
    if (m_active_page != page)
        m_fold_visit.end();

    if (!m_parent->is_active_and_shown_tab((wxPanel*)this))
    {
        Tab* current_tab = dynamic_cast<Tab*>(m_parent->get_current_tab());

        m_page_view->Freeze();

        if (current_tab)
        {
            current_tab->clear_pages();
            current_tab->unselect_tree_item();
        }
        m_active_page = page;
        // BBS: not changed
        // update_undo_buttons();
        this->OnActivate();
        m_parent->set_active_tab(this);

        m_page_view->Thaw();
        return false;
    }

    //process logic in the same tab when select treeCtrlItem
    if (m_active_page == page)
        return false;

    m_active_page = page;

    auto throw_if_canceled = std::function<void()>([this](){
#ifdef WIN32
            //BBS: GUI refactor
            //TODO: remove this call currently, after refactor, there is Paint event in the queue
            //this call will cause OnPaint immediately, which will cause crash
            //wxCheckForInterrupt(m_tabctrl);
            if (m_page_switch_planned)
                throw UIBuildCanceled();
#else // WIN32
            (void)this; // silence warning
#endif
        });

    try {
        m_page_view->Freeze();
        // clear pages from the controls
        clear_pages();
        throw_if_canceled();

        //BBS: GUI refactor
        if (wxGetApp().mainframe!=nullptr && wxGetApp().mainframe->is_active_and_shown_tab(m_parent))
            activate_selected_page(throw_if_canceled);

        #ifdef __linux__
            no_updates.reset(nullptr);
        #endif

        // BBS: not changed
        // update_undo_buttons();
        throw_if_canceled();

        //BBS: GUI refactor
        //m_hsizer->Layout();
        m_parent->Layout();
        throw_if_canceled();
        // Refresh();

        m_page_view->Thaw();
    } catch (const UIBuildCanceled&) {
	    if (m_active_page)
		    m_active_page->clear();
        m_page_view->Thaw();
        return true;
    }

    return false;
}

void Tab::OnKeyDown(wxKeyEvent& event)
{
    if (event.GetKeyCode() == WXK_TAB)
        m_tabctrl->Navigate(event.ShiftDown() ? wxNavigationKeyEvent::IsBackward : wxNavigationKeyEvent::IsForward);
    else
        event.Skip();
}

void Tab::compare_preset()
{
    wxGetApp().mainframe->diff_dialog().show(m_type);
}

void Tab::transfer_options(const std::string &name_from, const std::string &name_to, std::vector<std::string> options)
{
    if (options.empty())
        return;

    Preset* preset_from = m_presets->find_preset(name_from);
    Preset* preset_to = m_presets->find_preset(name_to);

    if (m_type == Preset::TYPE_PRINTER) {
         auto it = std::find(options.begin(), options.end(), "extruders_count");
         if (it != options.end()) {
             // erase "extruders_count" option from the list
             options.erase(it);
             // cache the extruders count
             static_cast<TabPrinter*>(this)->cache_extruder_cnt(&preset_from->config);
         }
    }
    cache_config_diff(options, &preset_from->config);

    if (name_to != m_presets->get_edited_preset().name )
        select_preset(preset_to->name);

    apply_config_from_cache();
    load_current_preset();
}

// Save the current preset into file.
// This removes the "dirty" flag of the preset, possibly creates a new preset under a new name,
// and activates the new preset.
// Wizard calls save_preset with a name "My Settings", otherwise no name is provided and this method
// opens a Slic3r::GUI::SavePresetDialog dialog.
//BBS: add project embedded preset relate logic
void Tab::save_preset(std::string name /*= ""*/, bool detach, bool save_to_project, bool from_input, std::string input_name,
                      ProjectPresetPrinters project_printers)
{
    // since buttons(and choices too) don't get focus on Mac, we set focus manually
    // to the treectrl so that the EVT_* events are fired for the input field having
    // focus currently.is there anything better than this ?
//!	m_tabctrl->OnSetFocus();
    if (from_input) {
        SavePresetDialog dlg(m_parent, m_type, m_mode, detach ? _u8L("Detached") : "");
        dlg.Show(false);
        dlg.input_name_from_other(input_name);
        wxCommandEvent evt(wxEVT_TEXT, GetId());
        dlg.GetEventHandler()->ProcessEvent(evt);
        dlg.confirm_from_other();
        name = input_name;
        // Edge: the detach button asked for a detached copy already; the dialog only adds to that.
        detach = detach || dlg.get_detach_value(m_type);
    }

    // Edge: the system process the Save dialog re-parents the preset onto (empty: keep its parent).
    std::string new_parent;
    if (name.empty()) {
        SavePresetDialog dlg(m_parent, m_type, m_mode, detach ? _u8L("Detached") : "");
        // Just-edit mode (filament editor from a filament's Edit button) saves a user preset under its own name
        // without asking; a modified system preset still gets the name dialog (parent: the editor's panel).
        if (!m_just_edit || m_presets->get_edited_preset().is_system) {
            if (dlg.ShowModal() != wxID_OK)
                return;
        }
        name = dlg.get_name();
        //BBS: add project embedded preset relate logic
        save_to_project = dlg.get_save_to_project_selection(m_type);
        project_printers = dlg.get_project_printers_selection(m_type);
        // Edge: the detach button asked for a detached copy already; the dialog only adds to that.
        detach           = detach || dlg.get_detach_value(m_type);
        if (!detach)
            new_parent = dlg.get_new_parent(m_type);
    }

#ifdef EDGE_PYTHON_PLUGINS
    m_presets->get_edited_preset().config.update_plugin_manifest();
    if (!confirm_save_with_unresolved_plugins(this, m_presets->get_edited_preset().config))
        return;
#endif

    //BBS record current preset name
    std::string curr_preset_name = m_presets->get_edited_preset().name;

    bool exist_preset = false;
    Preset* new_preset = m_presets->find_preset(name, false);
    if (new_preset) {
        exist_preset = true;
    }

    Preset* _current_printer = nullptr;
    if (m_presets->type() == Preset::TYPE_FILAMENT) {
        _current_printer = const_cast<Preset*>(&wxGetApp().preset_bundle->printers.get_selected_preset_base());
    }
    // Save the preset into Slic3r::data_dir / presets / section_name / preset_name.json
    // Per-nozzle process P8: a tool's profile is saved with its own plate-wide values (its layer height...), not the Plate's.
    const bool tool_view = m_type == Preset::TYPE_PRINT && m_preset_bundle->nozzle_tool_view() >= 0;
    if (tool_view)
        m_preset_bundle->nozzle_tool_view_before_save();
    // Edge: "Use for every printer" unticked on a user preset binds it to the selected printer's system base,
    // the same one-printer list a new user filament gets above.
    const std::string bind_printer = project_printers == ProjectPresetPrinters::ThisPrinter ?
                                         wxGetApp().preset_bundle->printers.get_selected_preset_base().name : std::string();
    m_presets->save_current_preset(name, detach, save_to_project, nullptr, _current_printer, project_printers, bind_printer, new_parent);
    if (tool_view)
        m_preset_bundle->nozzle_tool_view_after_save();

    //BBS create new settings
    new_preset = m_presets->find_preset(name, false, true);
    //Preset* preset = &m_presets.preset(it - m_presets.begin(), true);
    if (!new_preset) {
        BOOST_LOG_TRIVIAL(info) << "create new preset failed";
        return;
    }

    // set sync_info for sync service
    if (exist_preset) {
        new_preset->sync_info = "update";
        BOOST_LOG_TRIVIAL(info) << "sync_preset: update preset = " << new_preset->name;
    }
    else {
        new_preset->sync_info = "create";
        if (wxGetApp().is_user_login())
            new_preset->user_id = wxGetApp().getAgent()->get_user_id();
        BOOST_LOG_TRIVIAL(info) << "sync_preset: create preset = " << new_preset->name;
    }
    new_preset->save_info();

    // Mark the print & filament enabled if they are compatible with the currently selected preset.
    // If saving the preset changes compatibility with other presets, keep the now incompatible dependent presets selected, however with a "red flag" icon showing that they are no more compatible.
    m_preset_bundle->update_compatible(PresetSelectCompatibleType::Never);
    // Add the new item into the UI component, remove dirty flags and activate the saved item.
    update_tab_ui();

    // Update the selection boxes at the plater.
    on_presets_changed();

    //BBS if create a new prset name, preset changed from preset name to new preset name
    if (!exist_preset) {
        wxGetApp().plater()->sidebar().update_presets_from_to(m_type, curr_preset_name, new_preset->name);
    }

    // If current profile is saved, "delete preset" button have to be enabled
    update_btns_enabling();

    if (m_type == Preset::TYPE_PRINTER)
        static_cast<TabPrinter*>(this)->m_initial_extruders_count = static_cast<TabPrinter*>(this)->m_extruders_count;

    // Parent preset is "default" after detaching, so we should to update UI values, related on parent preset
    if (detach || !new_parent.empty())
        update_ui_items_related_on_parent_preset(m_presets->get_selected_preset_parent());

    update_changed_ui();

    /* If filament preset is saved for multi-material printer preset,
     * there are cases when filament comboboxs are updated for old (non-modified) colors,
     * but in full_config a filament_colors option aren't.*/
    if (m_type == Preset::TYPE_FILAMENT && wxGetApp().extruders_edited_cnt() > 1)
        wxGetApp().plater()->force_filament_colors_update();

    {
        // Profile compatiblity is updated first when the profile is saved.
        // Update profile selection combo boxes at the depending tabs to reflect modifications in profile compatibility.
        std::vector<Preset::Type> dependent;
        switch (m_type) {
        case Preset::TYPE_PRINT:
            dependent = { Preset::TYPE_FILAMENT };
            break;
        case Preset::TYPE_SLA_PRINT:
            dependent = { Preset::TYPE_SLA_MATERIAL };
            break;
        case Preset::TYPE_PRINTER:
            if (static_cast<const TabPrinter*>(this)->m_printer_technology == ptFFF)
                dependent = { Preset::TYPE_PRINT, Preset::TYPE_FILAMENT };
            else
                dependent = { Preset::TYPE_SLA_PRINT, Preset::TYPE_SLA_MATERIAL };
            break;
        default:
            break;
        }
        for (Preset::Type preset_type : dependent)
            wxGetApp().get_tab(preset_type)->update_tab_ui();
    }

    // update preset comboboxes in DiffPresetDlg (once it has been built: it reads the bundle when it is)
    if (DiffPresetDialog* diff_dlg = wxGetApp().mainframe != nullptr ? wxGetApp().mainframe->diff_dialog_if_built() : nullptr)
        diff_dlg->update_presets(m_type);
}

// Called for a currently selected preset.
bool delete_user_preset_by_name(Preset::Type type, std::string delete_preset_name, std::string &selected_preset_name)
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format("select preset, name %1%") % delete_preset_name;
    if (delete_preset_name.empty()) return false;

    // Find an alternate preset to be selected after the current preset is deleted.
    if (type != Preset::TYPE_FILAMENT && type != Preset::TYPE_PRINT) return false;
    PresetCollection &m_presets = type == Preset::TYPE_FILAMENT ? static_cast<PresetCollection &>(wxGetApp().preset_bundle->filaments) : wxGetApp().preset_bundle->prints;
    if (delete_preset_name == selected_preset_name) {
        const std::deque<Preset> &presets     = m_presets.get_presets();
        size_t                    idx_current = m_presets.get_idx_selected();

        // Find the visible preset.
        size_t idx_new = idx_current;
        if (idx_current > presets.size()) idx_current = presets.size();
        if (idx_current < 0) idx_current = 0;
        if (idx_new < presets.size())
            for (; idx_new < presets.size() && (presets[idx_new].name == delete_preset_name || !presets[idx_new].is_visible); ++idx_new)
                ;
        if (idx_new == presets.size())
            for (idx_new = idx_current - 1; idx_new > 0 && (presets[idx_new].name == delete_preset_name || !presets[idx_new].is_visible); --idx_new)
                ;
        selected_preset_name = presets[idx_new].name;
        BOOST_LOG_TRIVIAL(info) << boost::format("cause by delete current ,choose the next visible, idx %1%, name %2%") % idx_new % selected_preset_name;
    }

    try {
        // BBS delete preset
        Preset *need_delete_preset = m_presets.find_preset(delete_preset_name);
        if (!need_delete_preset || need_delete_preset->name != delete_preset_name || !need_delete_preset->is_user()) {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" can't find delete preset and name: %1%") % delete_preset_name;
            return false;
        }
        if (!need_delete_preset->setting_id.empty()) {
            BOOST_LOG_TRIVIAL(info) << "delete preset = " << need_delete_preset->name << ", setting_id = " << need_delete_preset->setting_id;
            m_presets.set_sync_info_and_save(need_delete_preset->name, need_delete_preset->setting_id, "delete", 0);
            wxGetApp().delete_preset_from_cloud(need_delete_preset->setting_id);
        } else {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" can't preset setting id is empty and name: %1%") % delete_preset_name;
        }
        if (m_presets.get_edited_preset().name == delete_preset_name) {
            m_presets.discard_current_changes();
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format("delete preset dirty and cancelled");
        }
        m_presets.delete_preset(need_delete_preset->name);
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " preset has been deleted, and preset name is: " << delete_preset_name;
    } catch (const std::exception &ex) {
        // FIXME add some error reporting!
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format("found exception when delete: %1% and preset name: %%") % ex.what() % delete_preset_name;
        return false;
    }

    return true;
}

void Tab::delete_preset(bool confirmed)
{
    auto current_preset = m_presets->get_selected_preset();
    // Don't let the user delete the ' - default - ' configuration.
    //BBS: add project embedded preset logic and refine is_external
    std::string action =  _utf8(L("Delete"));
    //std::string action = current_preset.is_external ? _utf8(L("remove")) : _utf8(L("delete"));
    // TRN  remove/delete
    wxString msg;
    bool     confirm_delete_third_party_printer = false;
    bool     is_base_preset                 = false;
    if (m_presets->get_preset_base(current_preset) == &current_preset) { //root preset
        is_base_preset = true;
        if (current_preset.type == Preset::Type::TYPE_PRINTER && !current_preset.is_system) { //Customize third-party printers
            Preset &current_preset = m_presets->get_selected_preset();
            // The same presets select_preset() deletes along with the printer.
            const int filament_preset_num = int(m_preset_bundle->filaments.get_user_presets_for_printer(current_preset.name).size());
            const int process_preset_num  = int(m_preset_bundle->prints.get_user_presets_for_printer(current_preset.name).size());

            // With nothing attached, the plain delete confirmation below is asked instead.
            if (filament_preset_num + process_preset_num > 0) {
                DeleteConfirmDialog
                    dlg(parent(), wxString(SLIC3R_APP_FULL_NAME) + " - " + _L("Delete"),
                        wxString::Format(_L("%d Filament Preset and %d Process Preset is attached to this printer. Those presets would be deleted if the printer is deleted."),
                                         filament_preset_num, process_preset_num));
                int res = dlg.ShowModal();
                if (res != wxID_OK) return;
                confirm_delete_third_party_printer = true;
            }
        }
        int count = 0;
        wxString presets;
        for (auto &preset2 : *m_presets)
            if (preset2.inherits() == current_preset.name) {
                ++count;
                presets += "\n - " + from_u8(preset2.name); // preset names are UTF-8 (OrcaSlicer #15419)
            }
        if (count > 0) {
            msg = _L("Presets inherited by other presets cannot be deleted!");
            msg += "\n";
            // Singular first, plural second (gettext's order); they were the other way round.
            msg += _L_PLURAL("The following preset inherits this preset.",
                            "The following presets inherit this preset.", count);
            wxString title = from_u8((boost::format(_utf8(L("%1% Preset"))) % action).str()); // action + _(L(" Preset"));
            MessageDialog(parent(), msg + presets, title, wxOK | wxICON_ERROR).ShowModal();
            return;
        }
    }

    BOOST_LOG_TRIVIAL(info) << boost::format("delete preset %1%, setting_id %2%, user_id %3%, base_id %4%, sync_info %5%, type %6%")
        %current_preset.name%current_preset.setting_id%current_preset.user_id%current_preset.base_id%current_preset.sync_info
        %Preset::get_type_string(m_type);
    PhysicalPrinterCollection& physical_printers = m_preset_bundle->physical_printers;

    if (m_type == Preset::TYPE_PRINTER && !physical_printers.empty())
    {
        // Check preset for delete in physical printers
        // Ask a customer about next action, if there is a printer with just one preset and this preset is equal to delete
        std::vector<std::string> ph_printers        = physical_printers.get_printers_with_preset(current_preset.name);
        std::vector<std::string> ph_printers_only   = physical_printers.get_printers_with_only_preset(current_preset.name);

        //if (!ph_printers.empty()) {
        //    msg += _L_PLURAL("The physical printer below is based on the preset, you are going to delete.",
        //                        "The physical printers below are based on the preset, you are going to delete.", ph_printers.size());
        //    for (const std::string& printer : ph_printers)
        //        msg += "\n    \"" + from_u8(printer) + "\",";
        //    msg.RemoveLast();
        //    msg += "\n" + _L_PLURAL("Note, that the selected preset will be deleted from this printer too.",
        //                            "Note, that the selected preset will be deleted from these printers too.", ph_printers.size()) + "\n\n";
        //}

        //if (!ph_printers_only.empty()) {
        //    msg += _L_PLURAL("The physical printer below is based only on the preset, you are going to delete.",
        //                        "The physical printers below are based only on the preset, you are going to delete.", ph_printers_only.size());
        //    for (const std::string& printer : ph_printers_only)
        //        msg += "\n    \"" + from_u8(printer) + "\",";
        //    msg.RemoveLast();
        //    msg += "\n" + _L_PLURAL("Note, that this printer will be deleted after deleting the selected preset.",
        //                            "Note, that these printers will be deleted after deleting the selected preset.", ph_printers_only.size()) + "\n\n";
        //}
        if (!ph_printers.empty() || !ph_printers_only.empty()) {
            msg += _L_PLURAL("Following preset will be deleted too.", "Following presets will be deleted too.", ph_printers.size() + ph_printers_only.size());
            for (const std::string &printer : ph_printers) msg += "\n    \"" + from_u8(printer) + "\",";
            for (const std::string &printer : ph_printers_only) msg += "\n    \"" + from_u8(printer) + "\",";
            msg.RemoveLast();
            // msg += "\n" + _L_PLURAL("Note, that the selected preset will be deleted from this printer too.",
            //                        "Note, that the selected preset will be deleted from these printers too.", ph_printers.size()) + "\n\n";
        }
    }

    if (is_base_preset && (current_preset.type == Preset::Type::TYPE_FILAMENT) && action == _utf8(L("Delete"))) {
        msg += from_u8(_u8L("Are you sure to delete the selected preset? \nIf the preset corresponds to a filament currently in use on your printer, please reset the filament information for that slot."));
    } else {
        // The action is always Delete here, and filling "%1%" with the capitalised button word read
        // "Are you sure to Delete the selected preset?"; the sentence of its own has translations.
        msg += _L("Are you sure to delete the selected preset?");
    }

    //BBS: add project embedded preset logic and refine is_external
    action =  _utf8(L("Delete"));
    //action = current_preset.is_external ? _utf8(L("Remove")) : _utf8(L("Delete"));
    // TRN  Remove/Delete
    wxString title = from_u8((boost::format(_utf8(L("%1% Preset"))) % action).str());  //action + _(L(" Preset"));
    if (current_preset.is_default || !(confirm_delete_third_party_printer || confirmed ||
        //wxID_YES != wxMessageDialog(parent(), msg, title, wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION).ShowModal())
        wxID_YES == MessageDialog(parent(), msg, title, wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION).ShowModal()))
        return;

    // if we just delete preset from the physical printer
    if (m_presets_choice->is_selected_physical_printer()) {
        PhysicalPrinter& printer = physical_printers.get_selected_printer();

        // just delete this preset from the current physical printer
        printer.delete_preset(m_presets->get_edited_preset().name);
        // select first from the possible presets for this printer
        physical_printers.select_printer(printer);

        this->select_preset(physical_printers.get_selected_printer_preset_name());
        return;
    }

    // delete selected preset from printers and printer, if it's needed
    if (m_type == Preset::TYPE_PRINTER && !physical_printers.empty())
        physical_printers.delete_preset_from_printers(current_preset.name);

    // Select will handle of the preset dependencies, of saving & closing the depending profiles, and
    // finally of deleting the preset.
    this->select_preset("", true);

    BOOST_LOG_TRIVIAL(info) << boost::format("delete preset finished");
}

void Tab::toggle_show_hide_incompatible()
{
    m_show_incompatible_presets = !m_show_incompatible_presets;
    if (m_presets_choice)
        m_presets_choice->set_show_incompatible_presets(m_show_incompatible_presets);
    update_show_hide_incompatible_button();
    update_tab_ui();
}

void Tab::update_show_hide_incompatible_button()
{
    //BBS: GUI refactor
    /*m_btn_hide_incompatible_presets->SetBitmap_(m_show_incompatible_presets ?
        m_bmp_show_incompatible_presets : m_bmp_hide_incompatible_presets);
    m_btn_hide_incompatible_presets->SetToolTip(m_show_incompatible_presets ?
        "Both compatible an incompatible presets are shown. Click to hide presets not compatible with the current printer." :
        "Only compatible presets are shown. Click to show both the presets compatible and not compatible with the current printer.");*/
}

void Tab::update_ui_from_settings()
{
    // Show the 'show / hide presets' button only for the print and filament tabs, and only if enabled
    // in application preferences.
    m_show_btn_incompatible_presets = true;
    bool show = m_show_btn_incompatible_presets && m_type != Slic3r::Preset::TYPE_PRINTER;
    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();
    //show ? m_btn_hide_incompatible_presets->Show() :  m_btn_hide_incompatible_presets->Hide();
    // If the 'show / hide presets' button is hidden, hide the incompatible presets.
    if (show) {
        update_show_hide_incompatible_button();
    }
    else {
        if (m_show_incompatible_presets) {
            m_show_incompatible_presets = false;
            update_tab_ui();
        }
    }
}

void Tab::create_line_with_widget(ConfigOptionsGroup* optgroup, const std::string& opt_key, const std::string& path, widget_t widget)
{
    Line line = optgroup->create_single_option_line(opt_key);
    line.widget = widget;
    line.label_path = path;

    // set default undo ui
    line.set_undo_bitmap(&m_bmp_white_bullet);
    line.set_undo_to_sys_bitmap(&m_bmp_white_bullet);
    line.set_undo_tooltip(&m_tt_white_bullet);
    line.set_undo_to_sys_tooltip(&m_tt_white_bullet);
    line.set_label_colour(&m_default_text_clr);

    optgroup->append_line(line);
}

// Return a callback to create a Tab widget to mark the preferences as compatible / incompatible to the current printer.
wxSizer* Tab::compatible_widget_create(wxWindow* parent, PresetDependencies &deps)
{
    deps.checkbox = new ::CheckBox(parent, wxID_ANY);
    wxGetApp().UpdateDarkUI(deps.checkbox, false, true);

    deps.checkbox_title = new wxStaticText(parent, wxID_ANY, _L("All"));
    deps.checkbox_title->SetFont(Label::Body_14);
    deps.checkbox_title->SetForegroundColour(wxColour("#363636"));
    wxGetApp().UpdateDarkUI(deps.checkbox_title, false, true);

    // ORCA modernize button style
    Button* btn = new Button(parent, _(L("Set")) + " " + dots);
    btn->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);
    deps.btn = btn;

    auto sizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add((deps.checkbox), 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add((deps.checkbox_title), 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add(new wxStaticText(parent, wxID_ANY, "  ")); // weirdly didnt apply AddSpacer or wxRIGHT border
    sizer->Add((deps.btn), 0, wxALIGN_CENTER_VERTICAL);

    auto on_toggle = [this, &deps](const bool &state){
        deps.checkbox->SetValue(state);
        deps.btn->Enable(!state);
        // All printers have been made compatible with this preset.
        if (state)
            this->load_key_value(deps.key_list, std::vector<std::string> {});
        this->get_field(deps.key_condition)->toggle(state);
        this->update_changed_ui();
    };

    deps.checkbox_title->Bind(wxEVT_LEFT_DOWN,([this, &deps, on_toggle](wxMouseEvent e) {
        if (e.GetEventType() == wxEVT_LEFT_DCLICK) return;
        on_toggle(!deps.checkbox->GetValue());
        e.Skip();
    }));

    deps.checkbox_title->Bind(wxEVT_LEFT_DCLICK,([this, &deps, on_toggle](wxMouseEvent e) {
        on_toggle(!deps.checkbox->GetValue());
        e.Skip();
    }));

    deps.checkbox->Bind(wxEVT_TOGGLEBUTTON, ([this, on_toggle](wxCommandEvent e) {
        on_toggle(e.IsChecked());
        e.Skip();
    }), deps.checkbox->GetId());

    if (deps.checkbox){
        bool is_empty = m_config->option<ConfigOptionStrings>(deps.key_list)->values.empty();
        deps.checkbox->SetValue(is_empty);
        deps.btn->Enable(!is_empty);
    }

    /*
    if (m_compatible_printers.checkbox) {
        bool is_empty = m_config->option<ConfigOptionStrings>("compatible_printers")->values.empty();
        m_compatible_printers.checkbox->SetValue(is_empty);
        is_empty ? m_compatible_printers.btn->Disable() : m_compatible_printers.btn->Enable();
    }

    if (m_compatible_prints.checkbox) {
        bool is_empty = m_config->option<ConfigOptionStrings>("compatible_prints")->values.empty();
        m_compatible_prints.checkbox->SetValue(is_empty);
        is_empty ? m_compatible_prints.btn->Disable() : m_compatible_prints.btn->Enable();
    }
    */

    deps.btn->Bind(wxEVT_BUTTON, ([this, parent, &deps](wxCommandEvent e)
    {
        // Collect names of non-default non-external profiles.
        PrinterTechnology printer_technology = m_preset_bundle->printers.get_edited_preset().printer_technology();
        PresetCollection &depending_presets  = (deps.type == Preset::TYPE_PRINTER) ? m_preset_bundle->printers :
                (printer_technology == ptFFF) ? m_preset_bundle->prints : m_preset_bundle->sla_prints;
        wxArrayString presets;
        for (size_t idx = 0; idx < depending_presets.size(); ++ idx)
        {
            Preset& preset = depending_presets.preset(idx);
            //BBS: add project embedded preset logic and refine is_external
            bool add = ! preset.is_default;
            //bool add = ! preset.is_default && ! preset.is_external;
            if (add && deps.type == Preset::TYPE_PRINTER)
                // Only add printers with the same technology as the active printer.
                add &= preset.printer_technology() == printer_technology;
            if (add)
                presets.Add(from_u8(preset.name));
        }

        wxMultiChoiceDialog dlg(parent, deps.dialog_title, deps.dialog_label, presets);
        wxGetApp().UpdateDlgDarkUI(&dlg);
        // Collect and set indices of depending_presets marked as compatible.
        wxArrayInt selections;
        auto *compatible_printers = dynamic_cast<const ConfigOptionStrings*>(m_config->option(deps.key_list));
        if (compatible_printers != nullptr && !compatible_printers->values.empty())
            for (auto preset_name : compatible_printers->values)
                for (size_t idx = 0; idx < presets.GetCount(); ++idx)
                    if (presets[idx] == from_u8(preset_name)) {
                        selections.Add(idx);
                        break;
                    }
        dlg.SetSelections(selections);
        std::vector<std::string> value;
        // Show the dialog.
        if (dlg.ShowModal() == wxID_OK) {
            selections.Clear();
            selections = dlg.GetSelections();
            for (auto idx : selections)
                value.push_back(presets[idx].ToUTF8().data());
            if (value.empty()) {
                deps.checkbox->SetValue(1);
                deps.btn->Disable();
            }
            // All depending_presets have been made compatible with this preset.
            this->load_key_value(deps.key_list, value);
            this->update_changed_ui();
        }
    }));

    return sizer;
}

// Return a callback to create a TabPrinter widget to edit bed shape
wxSizer* TabPrinter::create_bed_shape_widget(wxWindow* parent)
{
    // ORCA modernize button style
    Button* btn = new Button(parent, _(L("Set")) + " " + dots);
    btn->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);

    auto sizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(btn, 0, wxALIGN_CENTER_VERTICAL);

    btn->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) {
            bool  is_configed_by_BBL = PresetUtils::system_printer_bed_model(m_preset_bundle->printers.get_edited_preset()).size() > 0;
            BedShapeDialog dlg(this);
            dlg.build_dialog(m_config->option<ConfigOptionPoints>("printable_area")->values,
                *m_config->option<ConfigOptionString>("bed_custom_texture"),
                *m_config->option<ConfigOptionString>("bed_custom_model"));
            if (dlg.ShowModal() == wxID_OK) {
                const std::vector<Vec2d>& shape = dlg.get_shape();
                const std::string& custom_texture = dlg.get_custom_texture();
                const std::string& custom_model = dlg.get_custom_model();
                if (!shape.empty())
                {
                    load_key_value("printable_area", shape);
                    load_key_value("bed_custom_texture", custom_texture);
                    load_key_value("bed_custom_model", custom_model);
                    update_changed_ui();
                }
            on_presets_changed();

            }
        }));

    {
        Search::OptionsSearcher& searcher = wxGetApp().sidebar().get_searcher();
        const Search::GroupAndCategory& gc = searcher.get_group_and_category("printable_area");
        searcher.add_key("bed_custom_texture", m_type, gc.group, gc.category);
        searcher.add_key("bed_custom_model", m_type, gc.group, gc.category);
    }

    return sizer;
}

void TabPrinter::cache_extruder_cnt(const DynamicPrintConfig* config/* = nullptr*/)
{
    const DynamicPrintConfig& cached_config = config ? *config : m_presets->get_edited_preset().config;
    if (Preset::printer_technology(cached_config) == ptSLA)
        return;

    // get extruders count
    auto* nozzle_diameter = dynamic_cast<const ConfigOptionFloats*>(cached_config.option("nozzle_diameter"));
    m_cache_extruder_count = nozzle_diameter->values.size(); //m_extruders_count;
}

// The printer settings the slicer resolves per-variant values from: the edited printer preset with the
// project's nozzle flow types over it, as in PresetBundle::full_fff_config().
std::vector<size_t> TabPrinter::extruder_variant_sources() const
{
    DynamicPrintConfig view;
    for (const char *key : { "single_extruder_multi_material", "nozzle_diameter", "printer_extruder_id", "printer_extruder_variant",
                             "extruder_variant_list", "extruder_type", "nozzle_volume_type" })
        if (const ConfigOption *opt = m_config->option(key))
            view.set_key_value(key, opt->clone());
    if (const ConfigOption *opt = m_preset_bundle->project_config.option("nozzle_volume_type"))
        view.set_key_value("nozzle_volume_type", opt->clone());
    return printer_extruder_variant_sources(view);
}

size_t TabPrinter::extruder_field_index(const std::string &key, size_t extruder_idx) const
{
    return printer_extruder_variant_value_index(*m_config, m_variant_sources, key, extruder_idx);
}

std::vector<size_t> TabPrinter::extruder_field_layout() const
{
    std::vector<size_t> layout;
    const std::vector<std::string> &keys = print_config_def.extruder_option_keys();
    for (size_t k = 0; k < keys.size(); ++k)
        for (size_t e = 0; e < m_extruders_count; ++e)
            if (const size_t slot = extruder_field_index(keys[k], e); slot != e)
                layout.insert(layout.end(), { k, e, slot });
    return layout;
}

void TabPrinter::update_extruder_variant_pages()
{
    if (m_printer_technology != ptFFF || m_pages.empty())
        return;
    m_variant_sources = extruder_variant_sources();
    if (extruder_field_layout() != m_extruder_field_layout)
        build_unregular_pages();
}

bool TabPrinter::apply_extruder_cnt_from_cache()
{
    if (m_presets->get_edited_preset().printer_technology() == ptSLA)
        return false;

    if (m_cache_extruder_count > 0) {
        m_presets->get_edited_preset().set_num_extruders(m_cache_extruder_count);
        m_cache_extruder_count = 0;
        return true;
    }
    return false;
}

bool Tab::validate_custom_gcodes()
{
    if (m_type != Preset::TYPE_FILAMENT &&
        (m_type != Preset::TYPE_PRINTER || static_cast<TabPrinter*>(this)->m_printer_technology != ptFFF))
        return true;
    if (m_active_page->title() != L("Custom G-code"))
        return true;

    // When we switch Settings tab after editing of the custom g-code, then warning message could ba already shown after KillFocus event
    // and then it's no need to show it again
    if (validate_custom_gcodes_was_shown) {
        validate_custom_gcodes_was_shown = false;
        return true;
    }

    bool valid = true;
    for (auto opt_group : m_active_page->m_optgroups) {
        assert(opt_group->opt_map().size() == 1);
        if (!opt_group->is_activated())
            break;
        std::string key = opt_group->opt_map().begin()->first;
        valid &= validate_custom_gcode(opt_group->title, boost::any_cast<std::string>(opt_group->get_value(key)));
        if (!valid)
            break;
    }
    return valid;
}

void Tab::set_just_edit(bool just_edit)
{
    m_just_edit = just_edit;
    if (just_edit) {
        m_presets_choice->Disable();
        m_btn_delete_preset->Disable();
    } else {
        m_presets_choice->Enable();
        m_btn_delete_preset->Enable();
    }
}

void Tab::compatible_widget_reload(PresetDependencies &deps)
{
    Field* field = this->get_field(deps.key_condition);
    if (!field)
        return;

    bool has_any = ! m_config->option<ConfigOptionStrings>(deps.key_list)->values.empty();
    has_any ? deps.btn->Enable() : deps.btn->Disable();
    deps.checkbox->SetValue(! has_any);

    field->toggle(! has_any);
}

void Tab::set_tooltips_text()
{
    // --- Tooltip text for reset buttons (for whole options group)
    // Text to be shown on the "Revert to system" aka "Lock to system" button next to each input field.
    //m_ttg_value_lock =		_(L("LOCKED LOCK icon indicates that the settings are the same as the system (or default) values "
    //                            "for the current option group"));
    //m_ttg_value_unlock =	_(L("UNLOCKED LOCK icon indicates that some settings were changed and are not equal "
    //                            "to the system (or default) values for the current option group.\n"
    //                            "Click to reset all settings for current option group to the system (or default) values."));
    //m_ttg_white_bullet_ns =	_(L("WHITE BULLET icon indicates a non system (or non default) preset."));
    //m_ttg_non_system =		&m_ttg_white_bullet_ns;
    // Text to be shown on the "Undo user changes" button next to each input field.
    //m_ttg_white_bullet =	_(L("WHITE BULLET icon indicates that the settings are the same as in the last saved "
    //                            "preset for the current option group."));
    //m_ttg_value_revert =	_(L("BACK ARROW icon indicates that the settings were changed and are not equal to "
    //                            "the last saved preset for the current option group.\n"
    //                            "Click to reset all settings for the current option group to the last saved preset."));

    // --- Tooltip text for reset buttons (for each option in group)
    // Text to be shown on the "Revert to system" aka "Lock to system" button next to each input field.
    //m_tt_value_lock =		_(L("LOCKED LOCK icon indicates that the value is the same as the system (or default) value."));
    m_tt_value_unlock =		_(L("Click to reset current value and attach to the global value."));
    // 	m_tt_white_bullet_ns=	_(L("WHITE BULLET icon indicates a non system preset."));
    //m_tt_non_system =		&m_ttg_white_bullet_ns;
    // Text to be shown on the "Undo user changes" button next to each input field.
    //m_tt_white_bullet =		_(L("WHITE BULLET icon indicates that the value is the same as in the last saved preset."));
    m_tt_value_revert =		_(L("Click to drop current modify and reset to saved value."));
}

//BBS: GUI refactor
Page::Page(wxWindow* parent, const wxString& title, int iconID, wxPanel* tab_owner) :
        m_tab_owner(tab_owner),
        m_parent(parent),
        m_title(title),
        m_iconID(iconID),
        view_key(into_u8(title))
{
    m_vsizer = (wxBoxSizer*)parent->GetSizer();
    m_page_title = NULL;
    m_item_color = &wxGetApp().get_label_clr_default();
}

void Page::reload_config()
{
    for (auto group : m_optgroups)
        group->reload_config();
}

void Page::update_visibility(const ViewFilter& mode, bool update_contolls_visibility)
{
    bool ret_val = false;
#if HIDE_FIRST_SPLIT_LINE
    // BBS: no line spliter for first group
    bool first = true;
#endif
    for (auto group : m_optgroups) {
        const ViewFilter group_mode = filter_for(*group, mode);
        ret_val = (update_contolls_visibility     ?
                   group->update_visibility(group_mode) :  // update visibility for all controlls in group
                   group->is_visible(group_mode)           // just detect visibility for the group
                   ) || ret_val;
#if HIDE_FIRST_SPLIT_LINE
        // BBS: no line spliter for first group
        if (update_contolls_visibility && ret_val && first) {
            if (group->stb) group->stb->Hide();
            first = false;
        }
#endif
    }

    if (update_contolls_visibility)
        update_view_footer(mode);

    m_show = ret_val;
#ifdef __WXMSW__
    if (!m_show) return;
    // BBS: fix field control position
    auto groups = this->m_optgroups;
    wxTheApp->CallAfter([groups]() {
        for (auto group : groups) {
            if (group->custom_ctrl) group->custom_ctrl->fixup_items_positions();
        }
    });
#endif
}

void Page::activate(const ViewFilter& mode, std::function<void()> throw_if_canceled)
{
#if 0 // BBS: page title
    if (m_page_title == NULL) {
        m_page_title = new Label(Label::Head_18, _(m_title), m_parent);
        m_vsizer->AddSpacer(30);
        m_vsizer->Add(m_page_title, 0, wxALIGN_CENTER);
        m_vsizer->AddSpacer(20);
    }
#else
    //m_vsizer->AddSpacer(10);
#endif
#if HIDE_FIRST_SPLIT_LINE
    // BBS: no line spliter for first group
    bool first = true;
#endif
    for (auto group : m_optgroups) {
        if (!group->activate(throw_if_canceled))
            continue;
        m_vsizer->Add(group->sizer, 0, wxEXPAND | (group->is_legend_line() ? (wxLEFT|wxTOP) : wxALL), 5);
        group->update_visibility(filter_for(*group, mode));
#if HIDE_FIRST_SPLIT_LINE
        if (first) group->stb->Hide();
        first = false;
#endif
        group->reload_config();
        throw_if_canceled();
    }


#ifdef __WXMSW__
    // BBS: fix field control position
    wxTheApp->CallAfter([this]() {
        for (auto group : m_optgroups) {
            if (group->custom_ctrl)
                group->custom_ctrl->fixup_items_positions();
        }
    });
#endif
}

void Page::ensure_view_footer()
{
    // Bambu settings view footer: "N more EdgeSlicer settings on this page - Show all" (mockup
    // tests/mockups/view_modes.html), and the Custom view's "N settings hidden on this page - Show". Created the
    // first time it has something to say, at the end of the page.
    if (m_view_footer || m_vsizer == nullptr)
        return;
    // Only while this page's groups are the ones in the (shared) page view: an inactive tab keeps its
    // m_active_page pointer after its controls were cleared for another tab.
    bool on_screen = false;
    for (const auto& group : m_optgroups)
        if (group->sizer != nullptr && m_vsizer->GetItem(group->sizer) != nullptr) {
            on_screen = true;
            break;
        }
    if (!on_screen)
        return;
    auto* footer = new wxPanel(m_parent, wxID_ANY);
    footer->SetBackgroundColour(m_parent->GetBackgroundColour());
    footer->SetName(_L("Settings hidden by the settings view"));
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);
    auto* text  = new Label(footer, Label::Body_12, wxEmptyString);
    text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#6B6B6B")));
    auto* show_all = new Button(footer, _L("Show all"));
    show_all->SetBorderWidth(0);
    show_all->SetFont(Label::Body_12);
    show_all->SetPaddingSize(wxSize(footer->FromDIP(4), 0));
    show_all->SetBackgroundColor(StateColor(std::pair(m_parent->GetBackgroundColour(), (int) StateColor::Normal)));
    show_all->SetTextColor(StateColor(std::pair(StateColor::darkModeColorFor(wxColour("#009688")), (int) StateColor::Normal)));
    show_all->SetCursor(wxCursor(wxCURSOR_HAND));
    show_all->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        wxGetApp().CallAfter([page = weak_from_this()]() {
            if (wxGetApp().get_view_choice() != ViewChoice::Custom)
                wxGetApp().save_view_choice(ViewChoice::Advanced);
            else if (const PageShp shown = page.lock())
                static_cast<Tab*>(shown->m_tab_owner)->reveal_hidden_settings(*shown);
        });
    });
    auto* customize = new Button(footer, _L("Customize"));
    customize->SetBorderWidth(0);
    customize->SetFont(Label::Body_12);
    customize->SetPaddingSize(wxSize(footer->FromDIP(4), 0));
    customize->SetBackgroundColor(StateColor(std::pair(m_parent->GetBackgroundColour(), (int) StateColor::Normal)));
    customize->SetTextColor(StateColor(std::pair(StateColor::darkModeColorFor(wxColour("#009688")), (int) StateColor::Normal)));
    customize->SetCursor(wxCursor(wxCURSOR_HAND));
    customize->SetToolTip(_L("Customize view"));
    customize->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        auto* tab = static_cast<Tab*>(m_tab_owner);
        wxGetApp().CallAfter([tab, key = view_key]() { show_custom_view_dialog(tab, tab->custom_view_kind(), key); });
    });
    sizer->Add(text, 0, wxALIGN_CENTER_VERTICAL);
    sizer->AddSpacer(footer->FromDIP(6));
    auto* buttons = new wxBoxSizer(wxHORIZONTAL);
    buttons->Add(show_all, 0, wxALIGN_CENTER_VERTICAL);
    buttons->Add(customize, 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add(buttons, 0, wxALIGN_CENTER_VERTICAL);
    footer->SetSizer(sizer);
    m_vsizer->Add(footer, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, footer->FromDIP(10));
    m_view_footer        = footer;
    m_view_footer_text   = text;
    m_view_footer_button = show_all;
    m_view_footer_customize = customize;
}

void Page::fit_view_footer()
{
    // In the sidebar a long translation has no room beside its buttons: they go below the text, which wraps.
    auto*     sizer = static_cast<wxBoxSizer*>(m_view_footer->GetSizer());
    auto*     text  = static_cast<Label*>(m_view_footer_text.get());
    const int room  = m_view_footer->GetParent()->GetClientSize().x - 2 * m_view_footer->FromDIP(10);
    if (sizer == nullptr || text == nullptr || room <= 0)
        return;
    text->Wrap(-1);
    sizer->SetOrientation(wxHORIZONTAL);
    if (sizer->CalcMin().x > room) {
        sizer->SetOrientation(wxVERTICAL);
        text->Wrap(room);
    }
    m_view_footer->InvalidateBestSize();
}

void Page::update_view_footer(const ViewFilter& filter)
{
    // Custom view: what the user hid. (A line its base hides is not counted: it is missing there too.)
    const bool ignored = static_cast<const Tab*>(m_tab_owner)->custom_view_ignored();
    const bool custom  = filter.custom != nullptr || ignored;
    // Lines this page shows in Advanced but the Bambu view hides (the per-printer toggles still apply).
    int hidden = 0;
    if (custom) {
        for (const auto& group : m_optgroups)
            hidden += int(group->lines_hidden_by_user(filter_for(*group, filter)).size());
    } else if (filter.bambu()) {
        const ViewFilter advanced = view_filter_for_level(comAdvanced);
        for (const auto& group : m_optgroups)
            for (const Line& line : group->get_lines()) {
                if (line.is_separator() || line.get_options().empty() || !line.toggle_visible)
                    continue;
                const std::vector<std::string> ids  = line_option_ids(line);
                const ConfigOptionMode         mode = line_mode(line);
                if (Slic3r::shown(line_show(advanced, ids, mode)) && !Slic3r::shown(line_show(filter, ids, mode)))
                    ++hidden;
            }
    }
    const bool show = hidden > 0 || ignored;
    if (show)
        ensure_view_footer();
    if (!m_view_footer)
        return;
    if (m_view_footer_text)
        static_cast<Label*>(m_view_footer_text.get())
            ->SetLabel(ignored ? _L("You hid every page here, so all of them show.") :
                       custom  ? wxString::Format(_L_PLURAL("%d setting hidden on this page", "%d settings hidden on this page", hidden), hidden) :
                                 wxString::Format(_L_PLURAL("%d more EdgeSlicer setting on this page",
                                                            "%d more EdgeSlicer settings on this page", hidden), hidden));
    if (auto* button = static_cast<Button*>(m_view_footer_button.get())) {
        button->SetLabel(custom ? _L("Show") : _L("Show all"));
        button->SetToolTip(custom ? _L("Show them until you change the settings view. Right-click one to show it again for good.") :
                                    _L("Switch the settings view to Advanced: every setting."));
        button->Show(!ignored);
    }
    if (m_view_footer_customize)
        m_view_footer_customize->Show(custom);
    if (m_view_footer->IsShown() != show || show) {
        m_view_footer->Show(show);
        fit_view_footer();
        m_view_footer->Layout();
        if (wxWindow* parent = m_view_footer->GetParent())
            parent->Layout();
    }
}

void Page::clear()
{
    for (auto group : m_optgroups)
        group->clear();
    m_page_title = NULL;
}

void Page::msw_rescale()
{
    for (auto group : m_optgroups)
        group->msw_rescale();
}

void Page::sys_color_changed()
{
    for (auto group : m_optgroups)
        group->sys_color_changed();
}

void Page::refresh()
{
    for (auto group : m_optgroups)
        group->refresh();
}

Field *Page::get_field(const t_config_option_key &opt_key, int opt_index /*= -1*/) const
{
    Field *field = nullptr;
    for (auto opt : m_optgroups) {
        field = opt->get_fieldc(opt_key, opt_index);
        if (field != nullptr) return field;
    }
    return field;
}

Line *Page::get_line(const t_config_option_key &opt_key)
{
    for (auto opt : m_optgroups)
        if (Line* line = opt->get_line(opt_key))
            return line;
    return nullptr;
}

bool Page::set_value(const t_config_option_key &opt_key, const boost::any &value)
{
    bool changed = false;
    for(auto optgroup: m_optgroups) {
        if (optgroup->set_value(opt_key, value))
            changed = true ;
    }
    return changed;
}

// package Slic3r::GUI::Tab::Page;
ConfigOptionsGroupShp Page::new_optgroup(const wxString &title, const wxString &icon, int noncommon_label_width /*= -1*/, bool is_extruder_og /* false */)
{
    //! config_ have to be "right"
    ConfigOptionsGroupShp optgroup  = is_extruder_og ? std::make_shared<ExtruderOptionsGroup>(m_parent, title, icon, m_config, true) // ORCA: add support for icons
        : std::make_shared<ConfigOptionsGroup>(m_parent, title, icon, m_config, true);
    optgroup->split_multi_line     = this->m_split_multi_line;
    optgroup->option_label_at_right = this->m_option_label_at_right;
    if (noncommon_label_width >= 0)
        optgroup->label_width = noncommon_label_width;

    // The section's name in the Custom settings view's file; one without a title gets a number.
    if (!title.empty())
        optgroup->view_key = into_u8(title);
    else
        optgroup->view_key = "#" + std::to_string(1 + std::count_if(m_optgroups.begin(), m_optgroups.end(), [](const auto& group) {
                                                          return group->title.empty();
                                                      }));
    optgroup->m_has_view_menu = [this]() { return static_cast<const Tab*>(m_tab_owner)->custom_view_sets() != nullptr; };
    optgroup->m_on_view_menu  = [this, group = optgroup.get()](const Line* line, wxWindow* where) {
        return static_cast<Tab*>(m_tab_owner)->show_custom_view_menu(*this, *group, line, where);
    };
    if (SettingsFolds::can_fold(static_cast<const Tab*>(m_tab_owner)->fold_kind(), view_key, optgroup->view_key)) {
        optgroup->m_is_folded     = [this, group = optgroup.get()]() { return static_cast<const Tab*>(m_tab_owner)->section_folded(view_key, group->view_key); };
        optgroup->m_changed_count = [this, group = optgroup.get()]() { return static_cast<const Tab*>(m_tab_owner)->changed_settings_count(*group); };
        // Later, and by name: taking over the text of the field in use can build the page again.
        optgroup->m_on_fold_click = [this, group = optgroup.get()]() {
            wxGetApp().CallAfter([tab = static_cast<Tab*>(m_tab_owner), page = view_key, section = group->view_key, folded = !group->is_folded()]() {
                if (wxGetApp().checked_tab(tab))
                    tab->fold_sections(page, {section}, folded, section);
            });
        };
    }

//BBS: GUI refactor
/*#ifdef __WXOSX__
    auto tab = parent()->GetParent()->GetParent();// GetParent()->GetParent();
#else
    auto tab = parent()->GetParent();// GetParent();
#endif*/
    auto tab = m_tab_owner;
    optgroup->set_config_category_and_type(m_title, static_cast<Tab*>(tab)->type());
    optgroup->m_on_change = [tab](t_config_option_key opt_key, boost::any value) {
        //! This function will be called from OptionGroup.
        //! Using of CallAfter is redundant.
        //! And in some cases it causes update() function to be recalled again
//!        wxTheApp->CallAfter([this, opt_key, value]() {
            static_cast<Tab*>(tab)->update_dirty();
            static_cast<Tab*>(tab)->on_value_change(opt_key, value);
//!        });
    };

    optgroup->m_get_initial_config = [tab]() {
        DynamicPrintConfig config = static_cast<Tab*>(tab)->m_presets->get_selected_preset().config;
        return config;
    };

    optgroup->m_get_sys_config = [tab]() {
        DynamicPrintConfig config = static_cast<Tab*>(tab)->m_presets->get_selected_preset_parent()->config;
        return config;
    };

    optgroup->have_sys_config = [tab]() {
        return static_cast<Tab*>(tab)->m_presets->get_selected_preset_parent() != nullptr;
    };

    optgroup->rescale_extra_column_item = [](wxWindow* win) {
        auto *ctrl = dynamic_cast<wxStaticBitmap*>(win);
        if (ctrl == nullptr)
            return;

        ctrl->SetBitmap(reinterpret_cast<ScalableBitmap*>(ctrl->GetClientData())->bmp());
    };

    m_optgroups.push_back(optgroup);

    return optgroup;
}

const ConfigOptionsGroupShp Page::get_optgroup(const wxString& title) const
{
    for (ConfigOptionsGroupShp optgroup : m_optgroups) {
        if (optgroup->title == title)
            return optgroup;
    }

    return nullptr;
}

void TabSLAMaterial::build()
{
    m_presets = &m_preset_bundle->sla_materials;
    load_initial_data();

    //auto page = add_options_page(L("Material"), "");

    //auto optgroup = page->new_optgroup(L("Material"));
    //optgroup->append_single_option_line("material_colour");
    //optgroup->append_single_option_line("bottle_cost");
    //optgroup->append_single_option_line("bottle_volume");
    //optgroup->append_single_option_line("bottle_weight");
    //optgroup->append_single_option_line("material_density");

    //optgroup->m_on_change = [this, optgroup](t_config_option_key opt_key, boost::any value)
    //{
    //    if (opt_key == "material_colour") {
    //        update_dirty();
    //        on_value_change(opt_key, value);
    //        return;
    //    }

    //    DynamicPrintConfig new_conf = *m_config;

    //    if (opt_key == "bottle_volume") {
    //        double new_bottle_weight =  boost::any_cast<double>(value)*(new_conf.option("material_density")->getFloat() / 1000);
    //        new_conf.set_key_value("bottle_weight", new ConfigOptionFloat(new_bottle_weight));
    //    }
    //    if (opt_key == "bottle_weight") {
    //        double new_bottle_volume =  boost::any_cast<double>(value)/new_conf.option("material_density")->getFloat() * 1000;
    //        new_conf.set_key_value("bottle_volume", new ConfigOptionFloat(new_bottle_volume));
    //    }
    //    if (opt_key == "material_density") {
    //        double new_bottle_volume = new_conf.option("bottle_weight")->getFloat() / boost::any_cast<double>(value) * 1000;
    //        new_conf.set_key_value("bottle_volume", new ConfigOptionFloat(new_bottle_volume));
    //    }

    //    load_config(new_conf);

    //    update_dirty();

    //    // BBS
    //    // Change of any from those options influences for an update of "Sliced Info"
    //    //wxGetApp().sidebar().Layout();
    //};

    //optgroup = page->new_optgroup(L("Layers"));
    //optgroup->append_single_option_line("initial_layer_height");

    //optgroup = page->new_optgroup(L("Exposure"));
    //optgroup->append_single_option_line("exposure_time");
    //optgroup->append_single_option_line("initial_exposure_time");

    //optgroup = page->new_optgroup(L("Corrections"));
    //auto line = Line{ m_config->def()->get("material_correction")->full_label, "" };
    //for (auto& axis : { "X", "Y", "Z" }) {
    //    auto opt = optgroup->get_option(std::string("material_correction_") + char(std::tolower(axis[0])));
    //    opt.opt.label = axis;
    //    line.append_option(opt);
    //}

    //optgroup->append_line(line);

    //page = add_options_page(L("Dependencies"), "wrench.png");
    //optgroup = page->new_optgroup(L("Profile dependencies"));

    //create_line_with_widget(optgroup.get(), "compatible_printers", "", [this](wxWindow* parent) {
    //    return compatible_widget_create(parent, m_compatible_printers);
    //});
    //
    //Option option = optgroup->get_option("compatible_printers_condition");
    //option.opt.full_width = true;
    //optgroup->append_single_option_line(option);

    //create_line_with_widget(optgroup.get(), "compatible_prints", "", [this](wxWindow* parent) {
    //    return compatible_widget_create(parent, m_compatible_prints);
    //});

    //option = optgroup->get_option("compatible_prints_condition");
    //option.opt.full_width = true;
    //optgroup->append_single_option_line(option);

    //build_preset_description_line(optgroup.get());

    //page = add_options_page(L("Material printing profile"), "printer.png");
    //optgroup = page->new_optgroup(L("Material printing profile"));
    //option = optgroup->get_option("material_print_speed");
    //optgroup->append_single_option_line(option);
}

// Reload current config (aka presets->edited_preset->config) into the UI fields.
void TabSLAMaterial::reload_config()
{
    this->compatible_widget_reload(m_compatible_printers);
    this->compatible_widget_reload(m_compatible_prints);
    Tab::reload_config();
}

void TabSLAMaterial::toggle_options()
{
    const Preset &current_printer = wxGetApp().preset_bundle->printers.get_edited_preset();
    std::string model = current_printer.config.opt_string("printer_model");
    m_config_manipulation.toggle_field("material_print_speed", model != "SL1");
}

void TabSLAMaterial::update()
{
    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptFFF)
        return;

    update_description_lines();
    Layout();

// #ys_FIXME. Just a template for this function
//     m_update_cnt++;
//     ! something to update
//     m_update_cnt--;
//
//     if (m_update_cnt == 0)
        wxGetApp().mainframe->on_config_changed(m_config);
}

void TabSLAPrint::build()
{
    m_presets = &m_preset_bundle->sla_prints;
    load_initial_data();

//    auto page = add_options_page(L("Layers and perimeters"), "layers");
//
//    auto optgroup = page->new_optgroup(L("Layers"));
//    optgroup->append_single_option_line("layer_height");
//    optgroup->append_single_option_line("faded_layers");
//
//    page = add_options_page(L("Supports"), "support"/*"sla_supports"*/);
//    optgroup = page->new_optgroup(L("Supports"));
//    optgroup->append_single_option_line("supports_enable");
//
//    optgroup = page->new_optgroup(L("Support head"));
//    optgroup->append_single_option_line("support_head_front_diameter");
//    optgroup->append_single_option_line("support_head_penetration");
//    optgroup->append_single_option_line("support_head_width");
//
//    optgroup = page->new_optgroup(L("Support pillar"));
//    optgroup->append_single_option_line("support_pillar_diameter");
//    optgroup->append_single_option_line("support_small_pillar_diameter_percent");
//    optgroup->append_single_option_line("support_max_bridges_on_pillar");
//
//    optgroup->append_single_option_line("support_pillar_connection_mode");
//    optgroup->append_single_option_line("support_buildplate_only");
//    // TODO: This parameter is not used at the moment.
//    // optgroup->append_single_option_line("support_pillar_widening_factor");
//    optgroup->append_single_option_line("support_base_diameter");
//    optgroup->append_single_option_line("support_base_height");
//    optgroup->append_single_option_line("support_base_safety_distance");
//
//    // Mirrored parameter from Pad page for toggling elevation on the same page
//    optgroup->append_single_option_line("support_object_elevation");
//
//    Line line{ "", "" };
//    line.full_width = 1;
//    line.widget = [this](wxWindow* parent) {
//        return description_line_widget(parent, &m_support_object_elevation_description_line);
//    };
//    optgroup->append_line(line);
//
//    optgroup = page->new_optgroup(L("Connection of the support sticks and junctions"));
//    optgroup->append_single_option_line("support_critical_angle");
//    optgroup->append_single_option_line("support_max_bridge_length");
//    optgroup->append_single_option_line("support_max_pillar_link_distance");
//
//    optgroup = page->new_optgroup(L("Automatic generation"));
//    optgroup->append_single_option_line("support_points_density_relative");
//    optgroup->append_single_option_line("support_points_minimal_distance");
//
//    page = add_options_page(L("Pad"), "");
//    optgroup = page->new_optgroup(L("Pad"));
//    optgroup->append_single_option_line("pad_enable");
//    optgroup->append_single_option_line("pad_wall_thickness");
//    optgroup->append_single_option_line("pad_wall_height");
//    optgroup->append_single_option_line("pad_brim_size");
//    optgroup->append_single_option_line("pad_max_merge_distance");
//    // TODO: Disabling this parameter for the beta release
////    optgroup->append_single_option_line("pad_edge_radius");
//    optgroup->append_single_option_line("pad_wall_slope");
//
//    optgroup->append_single_option_line("pad_around_object");
//    optgroup->append_single_option_line("pad_around_object_everywhere");
//    optgroup->append_single_option_line("pad_object_gap");
//    optgroup->append_single_option_line("pad_object_connector_stride");
//    optgroup->append_single_option_line("pad_object_connector_width");
//    optgroup->append_single_option_line("pad_object_connector_penetration");
//
//    page = add_options_page(L("Hollowing"), "hollowing");
//    optgroup = page->new_optgroup(L("Hollowing"));
//    optgroup->append_single_option_line("hollowing_enable");
//    optgroup->append_single_option_line("hollowing_min_thickness");
//    optgroup->append_single_option_line("hollowing_quality");
//    optgroup->append_single_option_line("hollowing_closing_distance");
//
//    page = add_options_page(L("Advanced"), "advanced");
//    optgroup = page->new_optgroup(L("Slicing"));
//    optgroup->append_single_option_line("slice_closing_radius");
//    optgroup->append_single_option_line("slicing_mode");
//
//    page = add_options_page(L("Output options"), "output+page_white");
//    optgroup = page->new_optgroup(L("Output file"));
//    Option option = optgroup->get_option("filename_format");
//    option.opt.full_width = true;
//    optgroup->append_single_option_line(option);
//
//    page = add_options_page(L("Dependencies"), "advanced");
//    optgroup = page->new_optgroup(L("Profile dependencies"));
//
//    create_line_with_widget(optgroup.get(), "compatible_printers", "", [this](wxWindow* parent) {
//        return compatible_widget_create(parent, m_compatible_printers);
//    });
//
//    option = optgroup->get_option("compatible_printers_condition");
//    option.opt.full_width = true;
//    optgroup->append_single_option_line(option);
//
//    build_preset_description_line(optgroup.get());
}

// Reload current config (aka presets->edited_preset->config) into the UI fields.
void TabSLAPrint::reload_config()
{
    this->compatible_widget_reload(m_compatible_printers);
    Tab::reload_config();
}

void TabSLAPrint::update_description_lines()
{
    Tab::update_description_lines();

    //if (m_active_page && m_active_page->title() == "Supports")
    //{
    //    bool is_visible = m_config->def()->get("support_object_elevation")->mode <= m_mode;
    //    if (m_support_object_elevation_description_line)
    //    {
    //        m_support_object_elevation_description_line->Show(is_visible);
    //        if (is_visible)
    //        {
    //            bool elev = !m_config->opt_bool("pad_enable") || !m_config->opt_bool("pad_around_object");
    //            m_support_object_elevation_description_line->SetText(elev ? "" :
    //                from_u8((boost::format(_u8L("\"%1%\" is disabled because \"%2%\" is on in \"%3%\" category.\n"
    //                    "To enable \"%1%\", please switch off \"%2%\""))
    //                    % _L("Object elevation") % _L("Pad around object") % _L("Pad")).str()));
    //        }
    //    }
    //}
}

void TabSLAPrint::toggle_options()
{
    if (m_active_page)
        m_config_manipulation.toggle_print_sla_options(m_config);
}

void TabSLAPrint::update()
{
    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptFFF)
        return;

    m_update_cnt++;

    m_config_manipulation.update_print_sla_config(m_config, true);

    update_description_lines();
    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();

    m_update_cnt--;

    if (m_update_cnt == 0) {
        toggle_options();

        // update() could be called during undo/redo execution
        // Update of objectList can cause a crash in this case (because m_objects doesn't match ObjectList)
        if (!wxGetApp().plater()->inside_snapshot_capture())
            wxGetApp().obj_list()->update_and_show_object_settings_item();

        wxGetApp().mainframe->on_config_changed(m_config);
    }
}

void TabSLAPrint::clear_pages()
{
    Tab::clear_pages();

    m_support_object_elevation_description_line = nullptr;
}

ConfigManipulation Tab::get_config_manipulation()
{
    auto load_config = [this]()
    {
        update_dirty();
        // Initialize UI components with the config values.
        reload_config();
        update();
    };

    auto cb_toggle_field = [this](const t_config_option_key& opt_key, bool toggle, int opt_index) {
        return toggle_option(opt_key, toggle, opt_index);
    };

    auto cb_toggle_line = [this](const t_config_option_key& opt_key, bool toggle) {
        return toggle_line(opt_key, toggle);
    };

    auto cb_set_option_label = [this](const t_config_option_key &opt_key, const wxString &label) {
        return set_option_label(opt_key, label);
    };

    auto cb_value_change = [this](const std::string& opt_key, const boost::any& value) {
        return on_value_change(opt_key, value);
    };

    auto cb_set_grey_note = [this](const t_config_option_key &opt_key, const wxString &note) {
        return set_grey_note(opt_key, note);
    };

    return ConfigManipulation(load_config, cb_toggle_field, cb_toggle_line, cb_value_change, nullptr, this, cb_set_option_label,
                              cb_set_grey_note);
}


} // GUI
} // Slic3r
