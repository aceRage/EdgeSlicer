#ifndef slic3r_Tab_hpp_
#define slic3r_Tab_hpp_

//	 The "Expert" tab at the right of the main tabbed window.
//
//	 This file implements following packages:
//	   Slic3r::GUI::Tab;
//	       Slic3r::GUI::Tab::Print;
//	       Slic3r::GUI::Tab::Filament;
//	       Slic3r::GUI::Tab::Printer;
//	   Slic3r::GUI::Tab::Page
//	       - Option page: For example, the Slic3r::GUI::Tab::Print has option pages "Layers and perimeters", "Infill", "Skirt and brim" ...
//	   Slic3r::GUI::SavePresetWindow
//	       - Dialog to select a new preset name to store the configuration.
//	   Slic3r::GUI::Tab::Preset;
//	       - Single preset item: name, file is default or external.

// wx/weakref.h (via wx/meta/convertible.h) uses std::is_base_of without including <type_traits>;
// GCC 15 (the Flatpak SDK) rejects it when nothing has pulled that header in first.
#include <type_traits>
#include <wx/weakref.h>
#include <wx/panel.h>
#include <wx/notebook.h>
#include <wx/listbook.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/bmpcbox.h>
#include <wx/bmpbuttn.h>
#include <wx/treectrl.h>
#include <wx/imaglist.h>

#include <map>
#include <set>
#include <string>
#include <vector>
#include <memory>

//#include "BedShapeDialog.hpp"
#include "Event.hpp"
#include "wxExtensions.hpp"
#include "ConfigManipulation.hpp"
#include "OptionsGroup.hpp"
#include "libslic3r/CustomView.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetGcodeSync.hpp"
#include "libslic3r/SettingsFolds.hpp"
//BBS: GUI refactor
#include "Notebook.hpp"
#include "ParamsPanel.hpp"
#include "Widgets/RoundedRectangle.hpp"
#include "Widgets/TextInput.hpp"
#include "Widgets/CheckBox.hpp" // ORCA

class TabCtrl;
// Ultra (support sets): the Support-set picker on the Process tab's Support page. The fork's
// themed combo lives in the global namespace, like TabCtrl above.
class ComboBox;
class Button;

namespace Slic3r {

class ModelConfig;
class ObjectBase;

namespace GUI {

class TabPresetComboBox;
class OG_CustomCtrl;

std::vector<InputShaperType> input_shaper_types_for_flavor(GCodeFlavor flavor);
class SegmentedToggle;
class NozzleChipRow;
class SettingsViewSelector;

// Page::view_key of every extruder page: their titles are numbered and translated.
constexpr const char* extruder_page_view_key = "extruder";

// Single Tab page containing a{ vsizer } of{ optgroups }
// package Slic3r::GUI::Tab::Page;
using ConfigOptionsGroupShp = std::shared_ptr<ConfigOptionsGroup>;
class Page: public std::enable_shared_from_this<Page>// : public wxScrolledWindow
{
	//BBS: GUI refactor
	wxPanel*		m_tab_owner;
	wxWindow*		m_parent;
	wxString		m_title;
	size_t			m_iconID;
	wxBoxSizer*		m_vsizer;
	// BBS: new layout
	wxStaticText*	m_page_title;
    bool            m_show = true;
    // Bambu settings view: "N more EdgeSlicer settings on this page - Show all"; Custom: "N settings hidden on this
    // page - Show" (destroyed with the page view).
    wxWeakRef<wxWindow> m_view_footer;
    wxWeakRef<wxWindow> m_view_footer_text;
    wxWeakRef<wxWindow> m_view_footer_button;
    wxWeakRef<wxWindow> m_view_footer_customize;
    void            update_view_footer(const ViewFilter& filter);
    void            ensure_view_footer();
    void            fit_view_footer();
public:
    // The labels of its settings follow the width of the sidebar.
    void            fit_width();
	//BBS: GUI refactor
    Page(wxWindow* parent, const wxString& title, int iconID, wxPanel* tab_owner);
	~Page() {}

	bool				m_is_modified_values{ false };
	bool				m_is_nonsys_values{ true };
	// Edge: how many of the page's settings are changed (Tab::changed_settings_count()), as its tab shows.
	int					m_changed_count{ 0 };
	// BBS
    bool            m_split_multi_line      = false;
    bool            m_option_label_at_right = false;

public:
	std::vector <ConfigOptionsGroupShp> m_optgroups;
	DynamicPrintConfig* m_config;
	// The page's name in the Custom settings view's file: its English title, extruder_page_view_key for an extruder's.
	std::string			view_key;
	// `filter` for the group's lines: in the Custom view, whether the user hid the page or the section.
	ViewFilter			filter_for(const ConfigOptionsGroup& group, const ViewFilter& filter) const;

	wxBoxSizer*	vsizer() const { return m_vsizer; }
	wxWindow*	parent() const { return m_parent; }
	const wxString&	title()	 const { return m_title; }
	size_t		iconID() const { return m_iconID; }
	void		set_config(DynamicPrintConfig* config_in) { m_config = config_in; }
	void		reload_config();
    void        update_visibility(const ViewFilter& filter, bool update_contolls_visibility);
    void        activate(const ViewFilter& filter, std::function<void()> throw_if_canceled);
    void        clear();
    void        msw_rescale();
    void        sys_color_changed();
    void        refresh();
	Field*		get_field(const t_config_option_key& opt_key, int opt_index = -1) const;
    Line *      get_line(const t_config_option_key &opt_key);
	bool		set_value(const t_config_option_key& opt_key, const boost::any& value);
	// BBS. Add is_extruder_og parameter.
	// `key`: the section's view_key, instead of its title.
	ConfigOptionsGroupShp	new_optgroup(const wxString& title, const wxString& icon = wxEmptyString, int noncommon_label_width = -1, bool is_extruder_og = false, const std::string& key = std::string());
	const ConfigOptionsGroupShp	get_optgroup(const wxString& title) const;

	bool		set_item_colour(const wxColour *clr) {
		if (m_item_color != clr) {
			m_item_color = clr;
			return true;
		}
		return false;
	}

	const wxColour	get_item_colour() {
			return *m_item_color;
	}
    bool get_show() const { return m_show && !m_optgroups.empty(); }

protected:
	// Color of TreeCtrlItem. The wxColour will be updated only if the new wxColour pointer differs from the currently rendered one.
	const wxColour*		m_item_color;
};


using PageShp = std::shared_ptr<Page>;
class Tab: public wxPanel
{
	//BBS: GUI refactor
protected:
	ParamsPanel*		m_parent;
/*#ifdef __WXOSX__
	wxPanel*			m_tmp_panel;
	int					m_size_move = -1;
#endif // __WXOSX__*/

    Preset::Type        m_type;
	std::string			m_name;
	const wxString		m_title;
	TabPresetComboBox*	m_presets_choice { nullptr };

	//BBS: GUI refactor
	wxPanel*			m_top_panel;
	wxStaticText* m_static_title;
	wxBoxSizer* m_main_sizer;
	wxBoxSizer* m_top_sizer;
	// The process, object, part, layer range and plate settings are in the sidebar; the others in their own windows.
	bool		in_sidebar() const { return m_type != Preset::TYPE_FILAMENT && m_type != Preset::TYPE_SLA_MATERIAL && m_type != Preset::TYPE_PRINTER; }
public:
	// In the sidebar: the page shown follows the width of the page view; what the preset row and the settings need at least.
	void		fit_page() { if (m_active_page != nullptr && in_sidebar()) { m_active_page->fit_width(); fit_page_header(); } }
	void		fit_page_header();
	int			min_width();
protected:
	void		size_top_row();
	wxBoxSizer* m_top_left_sizer;
	wxGridSizer* m_top_right_sizer;
	wxBoxSizer* m_select_sizer;
	wxBoxSizer* m_tree_sizer;

	ScalableButton*		m_btn_compare_preset;
	ScalableButton*		m_btn_save_preset;
	ScalableButton*		m_btn_delete_preset;
	// Printer tab only: copies the open extruder page's settings to the other extruders. Shown on those pages.
	ScalableButton*		m_btn_extruder_sync {nullptr};
	// Filament and Process tabs only: stars the selected preset (favourite filaments / process presets), next to the preset combo.
	ScalableButton*		m_btn_favorite {nullptr};
	bool				m_searching {false};
	int					m_favorite_subscription {0};
	void				update_favorite_button();
	//ScalableButton*		m_btn_edit_ph_printer {nullptr};
	//ScalableButton*		m_btn_hide_incompatible_presets;
	//wxBoxSizer*			m_hsizer;
	//wxBoxSizer*			m_left_sizer;
	TabCtrl*			m_tabctrl;
	bool				m_page_strip_shown { true }; // see show_page_strip()
	wxImageList*		m_icons;

	wxScrolledWindow*	m_page_view {nullptr};
	//wxBoxSizer*			m_page_sizer {nullptr};

    //ModeSizer*			m_mode_sizer {nullptr};

   	struct PresetDependencies {
		Preset::Type type	  = Preset::TYPE_INVALID;
		::CheckBox*   checkbox = nullptr;
		wxStaticText* checkbox_title = nullptr;
		Button 	*btn  = nullptr;
		std::string  key_list; // "compatible_printers"
		std::string  key_condition;
		wxString     dialog_title;
		wxString     dialog_label;
	};
	PresetDependencies 	m_compatible_printers;
	PresetDependencies 	m_compatible_prints;

    /* Indicates, that default preset or preset inherited from default is selected
     * This value is used for a options color updating
     * (use green color only for options, which values are equal to system values)
     */
    bool                    m_is_default_preset {false};

	// just be used for edit filament dialog
    bool m_just_edit{false};

	ScalableButton*			m_undo_btn;
	ScalableButton*			m_undo_to_sys_btn;
	//ScalableButton*			m_question_btn;
	ScalableButton*			m_btn_search;
    StaticBox *				m_search_item;
    TextInput *				m_search_input;

	// Cached bitmaps.
	// A "flag" icon to be displayned next to the preset name in the Tab's combo box.
	ScalableBitmap			m_bmp_show_incompatible_presets;
	ScalableBitmap			m_bmp_hide_incompatible_presets;
	// Bitmaps to be shown on the "Revert to system" aka "Lock to system" button next to each input field.
	ScalableBitmap 			m_bmp_value_lock;
	ScalableBitmap 			m_bmp_value_unlock;
	ScalableBitmap 			m_bmp_white_bullet;
	// The following bitmap points to either m_bmp_value_unlock or m_bmp_white_bullet, depending on whether the current preset has a parent preset.
	ScalableBitmap 		   *m_bmp_non_system;
	// Bitmaps to be shown on the "Undo user changes" button next to each input field.
	ScalableBitmap 			m_bmp_value_revert;
    // Bitmaps to be shown on the "Undo user changes" button next to each input field.
    ScalableBitmap 			m_bmp_edit_value;

    std::vector<ScalableButton*>	m_scaled_buttons = {};
    std::vector<ScalableBitmap*>	m_scaled_bitmaps = {};
    std::vector<ScalableBitmap>     m_scaled_icons_list = {};

	// Colors for ui "decoration"
	wxColour			m_sys_label_clr;
	wxColour			m_modified_label_clr;
	wxColour			m_default_text_clr;

	// Tooltip text for reset buttons (for whole options group)
	wxString			m_ttg_value_lock;
	wxString			m_ttg_value_unlock;
	wxString			m_ttg_white_bullet_ns;
	// The following text points to either m_ttg_value_unlock or m_ttg_white_bullet_ns, depending on whether the current preset has a parent preset.
	wxString			*m_ttg_non_system;
	// Tooltip text to be shown on the "Undo user changes" button next to each input field.
	wxString			m_ttg_white_bullet;
	wxString			m_ttg_value_revert;

	// Tooltip text for reset buttons (for each option in group)
	wxString			m_tt_value_lock;
	wxString			m_tt_value_unlock;
	// The following text points to either m_tt_value_unlock or m_ttg_white_bullet_ns, depending on whether the current preset has a parent preset.
	wxString			*m_tt_non_system;
	// Tooltip text to be shown on the "Undo user changes" button next to each input field.
	wxString			m_tt_white_bullet;
	wxString			m_tt_value_revert;

	int					m_icon_count;
	std::map<std::string, size_t>	m_icon_index;		// Map from an icon file name to its index
	std::map<wxString, std::string>	m_category_icon;	// Map from a category name to an icon file name
	std::vector<PageShp>			m_pages;
	Page*				m_active_page {nullptr};
	bool				m_disable_tree_sel_changed_event {false};
	// Per-nozzle process P9: the page held across a refresh (hold_page / release_page) and how many holds are open.
	wxString			m_held_page;
	int					m_held_page_depth {0};
	bool				m_show_incompatible_presets;
	int					m_last_select_item = -1;

    std::vector<Preset::Type>	m_dependent_tabs;
	enum OptStatus { osSystemValue = 1, osInitValue = 2 };
	std::map<std::string, int>	m_options_list;
	int							m_opt_status_value = 0;

	bool				m_is_modified_values{ false };
	bool				m_is_nonsys_values{ true };
	bool				m_postpone_update_ui {false};

    void                set_type();

    int                 m_em_unit;
    // To avoid actions with no-completed Tab
    bool                m_completed { false };
    ConfigOptionMode    m_mode = comAdvanced; // to correct first Tab update_visibility() set mode to Advanced

	struct Highlighter
	{
		void set_timer_owner(wxEvtHandler* owner, int timerid = wxID_ANY);
		void init(std::pair<OG_CustomCtrl*, bool*>);
		void blink();
		void invalidate();

	private:
		OG_CustomCtrl*	m_custom_ctrl	{nullptr};
		bool*			m_show_blink_ptr{nullptr};
		int				m_blink_counter	{0};
	    wxTimer         m_timer;
	}
    m_highlighter;

	DynamicPrintConfig 	m_cache_config;
    t_config_option_keys m_cache_config_keys;
    // Ultra: one line per settings carry done during the current select_preset() (printer-switch
    // process carry, auto-transferred modifications); shown as ONE notification when it finishes.
    std::vector<std::string> m_carry_notes;
    void                     show_carry_notification();

    struct FlowVariantView
    {
        enum class EditScope { ActiveMode, Both };

        ConfigFlowDomain domain { ConfigFlowDomain::Process };
        std::vector<PageShp> pages;
        wxPanel* host { nullptr };
        SegmentedToggle* selector { nullptr };
        Button* copy_btn { nullptr };
        std::vector<std::string> modes;
        std::string selected_mode;
        EditScope edit_scope { EditScope::ActiveMode };
        std::function<const std::vector<std::string>&()> options;
        std::function<bool(const std::string&)> is_option;

        // Per-nozzle process P1 (process tab, printers with several physical extruders): which nozzle the
        // speed page shows (Left / Right, T1..Tn) and the process that nozzle takes its speeds from.
        SegmentedToggle*         nozzle_selector { nullptr };
        ::ComboBox*              nozzle_process_combo { nullptr };
        Button*                  nozzle_apply_btn { nullptr };
        wxStaticText*            nozzle_note { nullptr };
        wxStaticText*            nozzle_mode_label { nullptr }; // "Nozzles edited separately"
        std::vector<wxString>    nozzle_labels;
        size_t                   selected_extruder { 0 };
        std::vector<std::string> nozzle_combo_names; // combo row -> preset name ("" = the plate's process)

        // Per-nozzle process P5 (filament tab): the Nozzle size switch, "0.2 | 0.4 | 0.6 | 0.8 | All". The fields
        // of a selected size show and edit that size's values (filament_nozzle_variants); All = the preset's own.
        SegmentedToggle*         size_selector { nullptr };
        Button*                  size_split_btn { nullptr }; // process tab: "Edit by nozzle size" / "Link nozzle sizes"
        std::vector<double>      sizes;            // the switch's sizes, All is the segment after them
        double                   selected_size { 0. }; // 0 = All
    };
    std::unique_ptr<FlowVariantView> m_flow_variant_view;


	bool				m_page_switch_running = false;
	bool				m_page_switch_planned = false;

    bool				m_is_timelapse_wipe_tower_already_prompted = false;

public:
	PresetBundle*		m_preset_bundle;
	bool				m_show_btn_incompatible_presets = false;
	PresetCollection*	m_presets = nullptr;
	DynamicPrintConfig*	m_config;
	ogStaticText*		m_parent_preset_description_line = nullptr;
	ScalableButton*		m_detach_preset_btn	= nullptr;

	// map of option name -> wxColour (color of the colored label, associated with option)
    // Used for options which don't have corresponded field
	std::map<std::string, wxColour>	m_colored_Label_colors;

    // Counter for the updating (because of an update() function can have a recursive behavior):
    // 1. increase value from the very beginning of an update() function
    // 2. decrease value at the end of an update() function
    // 3. propagate changed configuration to the Plater when (m_update_cnt == 0) only
    int                 m_update_cnt = 0;

	// Basic | Advanced | Bambu | Custom (filament / printer tab header; replaced the "Advance" switch).
	SettingsViewSelector* m_mode_view = nullptr;
	// Bambu settings view: base keys outside Bambu Studio's list that this tab shows anyway (differ from the
	// system preset, or overridden by the selected object). Sticky: a key stays until the page is rebuilt,
	// the preset or selection changes, or the view changes, so a reset line does not vanish under the cursor.
	std::set<std::string> m_view_exceptions;
	// Custom settings view: base keys whose value is not saved in the preset; sticky as well.
	std::set<std::string> m_view_unsaved;
	// Both sets as the pages were last shown with (Custom view).
	std::pair<std::set<std::string>, std::set<std::string>> m_view_exceptions_shown;
	// Custom settings view: the user hid every page of this tab, so the base view shows.
	bool                  m_custom_view_ignored = false;
	// The section a jump to a setting opened although it is folded.
	SettingsFoldVisit     m_fold_visit;
	bool                  m_view_refresh_pending = false;
	// The printer is a Bambu Lab printer (Bambu view: Bambu's BBL-only hides, design D15). Cached:
	// PresetBundle::is_bbl_vendor() scans every vendor's models.
	bool                  m_view_bbl_printer = false;
	void                  refresh_view_printer_flag();
	// The view keeps track of changed settings: Bambu, and Custom once something is hidden.
	bool                  view_has_exceptions() const;
	std::set<std::string> compute_view_exceptions();
	std::set<std::string> settings_off_system_preset();
	std::set<std::string> settings_not_saved() const;
	std::set<std::string> compute_view_unsaved();
	void                  update_view_exceptions();
	// Model tabs add the process tab's exceptions and the object's own overrides.
	virtual void          add_view_exceptions(std::set<std::string>& /*keys*/) {}

public:
	// BBS
	Tab(ParamsPanel* parent, const wxString& title, Preset::Type type);

    ~Tab();

	wxWindow*	parent() const { return m_parent; }
	wxString	title()	 const { return m_title; }
	// Ultra: the phone API mirrors this tab's pages / option groups / lines.
	const std::vector<PageShp>& get_pages() const { return m_pages; }
	// Edge MCP (settings_list_pages / settings_page_select): the strip of page tabs (Quality, Strength, ...).
	TabCtrl*	page_strip() const { return m_tabctrl; }
	// Edge: whether this tab shows the strip itself. Without it the pages, the one shown and the numbers are still the
	// strip's: the icons beside the sidebar (SettingsPageTabs) read and select them there.
	void		show_page_strip(bool show);
	std::string	name()	 const { return m_presets->name(); }
    Preset::Type type()  const { return m_type; }
    // The tab is already constructed.
    bool 		completed() const { return m_completed; }
	virtual bool supports_printer_technology(const PrinterTechnology tech) const = 0;

	void		create_preset_tab();
    void        add_scaled_button(wxWindow* parent, ScalableButton** btn, const std::string& icon_name,
                                  const wxString& label = wxEmptyString,
                                  long style = wxBU_EXACTFIT | wxNO_BORDER);
    void        add_scaled_bitmap(wxWindow* parent, ScalableBitmap& btn, const std::string& icon_name);
	void		update_ui_items_related_on_parent_preset(const Preset* selected_preset_parent);
    void		load_current_preset();
    //BBS: reactive preset combo box
    void        reactive_preset_combo_box();
	void        rebuild_page_tree();
    void		update_btns_enabling();
    void		update_preset_choice();
    // Select a new preset, possibly delete the current one.
	bool		select_preset(std::string preset_name = "", bool delete_current = false, const std::string& last_selected_ph_printer_name = "", bool force_select = false);
	bool		may_discard_current_dirty_preset(PresetCollection* presets = nullptr, const std::string& new_printer_name = "", bool no_transfer = false);

    virtual void    clear_pages();
    virtual void    update_description_lines();
    virtual void    activate_selected_page(std::function<void()> throw_if_canceled);

	void		OnTreeSelChange(wxCommandEvent& event);
	void		OnKeyDown(wxKeyEvent& event);

	void		compare_preset();
	void		transfer_options(const std::string&name_from, const std::string&name_to, std::vector<std::string> options);
	//BBS: add project embedded preset relate logic
	void        save_preset(std::string name = std::string(), bool detach = false, bool save_to_project = false, bool from_input = false, std::string input_name = "",
	                        ProjectPresetPrinters project_printers = ProjectPresetPrinters::Keep);
	//void		save_preset(std::string name = std::string(), bool detach = false);

	// confirmed: the caller asked the user already (the preset managers' "Used by..." prompt); presets
	// other presets inherit are still refused.
	void		delete_preset(bool confirmed = false);
	void		toggle_show_hide_incompatible();
	void		update_show_hide_incompatible_button();
	void		update_ui_from_settings();
	void		update_label_colours();
	void		decorate();
	void		update_changed_ui();
	void		get_sys_and_mod_flags(const std::string& opt_key, bool& sys_page, bool& modified_page);
	int			changed_settings_count(const Page& page) const;
	int			count_changed_settings(const std::vector<std::string>& keys) const;
	// Opens the section that holds the setting for this visit, if it is folded, and folds the one of the last jump again.
	void		open_section_of(const std::string& opt_key);
	void		show_changed_folds(const std::vector<std::string>& sections);
	// The notes and buttons of the page that show only at times ("Startup sound..."): a section that opens shows all it
	// has, and this hides again those that do not belong there now.
	virtual void	update_optional_rows();
	// The settings what the tab shows sets itself (an object, part, layer range, plate); null for a preset.
	virtual const std::vector<std::string>* own_settings() const { return nullptr; }
	void		update_changed_tree_ui();
	void		update_undo_buttons();

	void		on_roll_back_value(const bool to_sys = false);

	PageShp		add_options_page(const wxString& title, const std::string& icon, bool is_extruder_pages = false);
	static wxString translate_category(const wxString& title, Preset::Type preset_type);

	virtual void	OnActivate();
	virtual void	on_preset_loaded() {}
	virtual void	build() = 0;
	virtual void	update() = 0;
	virtual void	toggle_options() = 0;
	virtual void	init_options_list();
    virtual void    update_custom_dirty() {}
	void			load_initial_data();
	void			update_dirty();
	//BBS update plater presets if update_plater_presets = true
	void			update_tab_ui(bool update_plater_presets = false);
	void			load_config(const DynamicPrintConfig& config);
	virtual void	reload_config();
#ifdef EDGE_PYTHON_PLUGINS
    // Preset writes from plugins (plugin/PluginPresetWriteApi.hpp) go through load_config(); they are
    // refused while the filament tab shows one nozzle size's values instead of the preset's own.
    virtual bool    shows_nozzle_size_view() const { return false; }
#endif
    void            update_mode();
    void            update_visibility();
    // The settings view this tab shows (level + optional Bambu filter, SettingsView.hpp). The one place the
    // filter is built: every page / group / line visibility update goes through it.
    ViewFilter      view_filter() const;
    const std::set<std::string>& view_exceptions() const { return m_view_exceptions; }
    // Custom settings view (TabCustomView.cpp). The part of the layout this tab follows; nullptr in the other views.
    CustomViewKind  custom_view_kind() const;
    const CustomViewSets* custom_view_sets() const;
    bool            custom_view_ignored() const { return m_custom_view_ignored; }
    bool            custom_view_keeps_a_page(const CustomViewSets& sets) const;
    // Its menus: on a row (nullptr: a section's title), and on an item of the page strip. False: none for these settings.
    bool            show_custom_view_menu(const Page& page, ConfigOptionsGroup& group, const Line* line, wxWindow* where);
    bool            show_custom_view_page_menu(int item, wxWindow* where);
    void            bind_custom_view_page_menu();
    // Brings the "Frequent" page of the process settings in line with the settings view and the user's list.
    virtual void    update_frequent_page() {}
    // Base keys whose value differs from the system preset or is not saved: hidden, they show in the Custom view.
    std::set<std::string> changed_settings();
    // The pages without a tab in the strip that would have one if the user had hidden nothing.
    std::vector<const Page*> pages_hidden_by_user() const;
    // Shows what the user hid on the page until the view changes.
    void            reveal_hidden_settings(const Page& page);
    // The sections folded to their title (TabFolds.cpp, libslic3r/SettingsFolds.hpp). None: this tab has none to fold.
    SettingsFoldKind fold_kind() const;
    bool            section_folded(const std::string& page, const std::string& section) const;
    // How many settings of the section are changed, counted as those of a page.
    int             changed_settings_count(const ConfigOptionsGroup& group) const;
    // Folds or opens sections of the pages with this key and remembers it. On the page shown, the title of `clicked`
    // stays where it is in the view. Nothing of the page is built again, but a field that had the focus in a section
    // now folded takes over its text first, which may do so.
    void            fold_sections(const std::string& page, const std::vector<std::string>& sections, bool folded, const std::string& clicked = std::string());
    // The sections of the page shown whose title can be clicked now: those the settings view hides are not among them.
    std::vector<std::string> foldable_sections(const Page& page) const;
    // Whether the page's settings are on screen, in the page view the settings tabs share.
    bool            page_shown(const Page& page) const;
    // Hides the rows of the folded sections again and updates the titles, after code showed a widget of a row.
    void            apply_folds();
    virtual void    msw_rescale();
    virtual void	sys_color_changed();
	Field*			get_field(const t_config_option_key& opt_key, int opt_index = -1) const;
	Line*			get_line(const t_config_option_key& opt_key);
	std::pair<OG_CustomCtrl*, bool*> get_custom_ctrl_with_blinking_ptr(const t_config_option_key& opt_key, int opt_index = -1);

    Field*          get_field(const t_config_option_key &opt_key, Page** selected_page, int opt_index = -1);
    void            toggle_option(const std::string &opt_key, bool toggle, int opt_index = -1);
    void            toggle_line(const std::string &opt_key, bool toggle); // BBS: hide some line
    void            set_option_label(const std::string &opt_key, const wxString &label);
    void            set_grey_note(const std::string &opt_key, const wxString &note);
	wxSizer*		description_line_widget(wxWindow* parent, ogStaticText** StaticText, wxString text = wxEmptyString);
	bool			current_preset_is_dirty() const;
	bool			saved_preset_is_dirty() const;
	void            update_saved_preset_from_current_preset();

	DynamicPrintConfig*	get_config() { return m_config; }
    PresetCollection *  get_presets() { return m_presets; }
    TabPresetComboBox *  get_combo_box() { return m_presets_choice; }

	virtual void    on_value_change(const std::string& opt_key, const boost::any& value);
    // Shows and hides the rows of the open page as the settings now ask and lays it out, as after an edit in it.
    void            refresh_page_rows();

    void            update_wiping_button_visibility();
	void			activate_option(const std::string& opt_key, const wxString& category);
    void			apply_searcher();
	void			cache_config_diff(const std::vector<std::string>& selected_options, const DynamicPrintConfig* config = nullptr);
	void			apply_config_from_cache();
    void            show_timelapse_warning_dialog();

	const std::map<wxString, std::string>& get_category_icon_map() { return m_category_icon; }
	//BBS: GUI refactor
	bool update_current_page_in_background(int& item);
	void unselect_tree_item();
	// BBS: new layout
	void set_expanded(bool value);
	void restore_last_select_item();

	static bool validate_custom_gcode(const wxString& title, const std::string& gcode);
	bool        validate_custom_gcodes();
    bool        validate_custom_gcodes_was_shown{ false };
    void        set_just_edit(bool just_edit);

    void						edit_custom_gcode(const t_config_option_key& opt_key);
    virtual const std::string&	get_custom_gcode(const t_config_option_key& opt_key);
    virtual void				set_custom_gcode(const t_config_option_key& opt_key, const std::string& value);

protected:
    // Under each G-code field of a copied printer (Machine G-code) or filament (PR 3, Advanced): how it compares with
    // the system preset's G-code (tests/design_printer_gcode_sync.md), "Compare with system" and "Review update".
    struct GcodeSyncLine
    {
        wxStaticText *status  = nullptr;
        wxWindow     *compare = nullptr;
        wxWindow     *review  = nullptr;
    };
    std::map<std::string, GcodeSyncLine> m_gcode_sync_lines; // G-code key -> its line
    // G-code key -> (signature of the compared texts, the result), so a value change elsewhere does not re-run the diff.
    std::map<std::string, std::pair<std::string, GcodeSync::FieldStatus>> m_gcode_sync_cache;
    // Appends the status line under the G-code field `key` of the group.
    void                add_gcode_sync_line(ConfigOptionsGroupShp group, const std::string& key);
    wxSizer*            gcode_sync_create_widget(wxWindow* parent, const std::string& key);
    void                update_gcode_sync_widgets();
    const GcodeSync::FieldStatus* gcode_sync_status(const std::string& key);

    void register_flow_variant_view(ConfigFlowDomain domain,
                                    const std::vector<PageShp>& pages,
                                    std::function<const std::vector<std::string>&()> options,
                                    std::function<bool(const std::string&)> is_option);
    void register_flow_variant_view(ConfigFlowDomain domain,
                                    const PageShp& page,
                                    std::function<const std::vector<std::string>&()> options,
                                    std::function<bool(const std::string&)> is_option)
    {
        register_flow_variant_view(domain, std::vector<PageShp> {page}, std::move(options), std::move(is_option));
    }
    void refresh_flow_variant_view();
    void update_flow_variant_view_visibility();
    size_t flow_variant_view_index() const;
    void destroy_flow_variant_header_controls();
    bool flow_variant_both_allowed() const;
    int  flow_variant_selector_index() const;
    void on_flow_variant_segment_selected(int index);
    bool enter_flow_variant_both();
    void on_copy_standard_to_high_flow();
    void maybe_dual_write_flow_variant(const std::string& opt_key);

    // Per-nozzle process P1 (tests/design_per_nozzle_process.md D5).
    // Nozzle switch labels for the edited printer: Left / Right on a Bambu two-extruder machine, T1..Tn on
    // other multi-extruder printers, empty when the printer takes no per-nozzle processes (or not a process tab).
    std::vector<wxString> nozzle_switch_labels() const;
    // The slot of `key` the fields show for the selected nozzle and flow mode when the edited process keeps
    // per-extruder slots for that key (an H2D / H2C / X2D process), else -1 (the flow-mode column).
    int  nozzle_slot_index(const std::string& key) const;
    // The process the selected nozzle takes its speeds from ("" = the plate's process, this one).
    std::string selected_nozzle_process() const;
    void on_nozzle_selected(int index);
    void on_nozzle_process_chosen(int row);
    void on_apply_nozzle_to_all();
    void refresh_nozzle_controls();
    void disable_fields_of_nozzle_process();
    void enable_fields_of_nozzle_process();
    // The edited process holds per-extruder slots for every nozzle (an H2D / H2C / X2D process), so its
    // nozzles can be edited separately, and whether they are (process_extruder_values).
    bool nozzle_layout_splittable() const;
    bool nozzle_values_split() const;

    // Per-nozzle process P5 hooks (the filament tab's Nozzle size switch, TabFilament).
    // The sizes the switch offers, empty for no switch.
    virtual std::vector<double> nozzle_size_choices() const { return {}; }
    // Whether the switch ends with "All" (the filament's own values); the process tab's sizes have no All.
    virtual bool nozzle_size_has_all() const { return true; }
    // The process tab: the edited process is split by nozzle size and the switch shows one of them.
    bool nozzle_size_slots_shown() const;
    void on_split_by_nozzle_size();
    // Called at the end of refresh_flow_variant_view(), once the fields are bound to their slots.
    virtual void after_flow_variant_view_refresh() {}
    // A field changed while a nozzle size is selected: store it as that size's value. True when handled.
    virtual bool on_nozzle_size_value_change(const std::string& /*opt_key*/) { return false; }
    // Adjusts m_options_list (the modified / system markers) before the fields are decorated.
    virtual void adjust_options_list() {}
    void on_nozzle_size_segment(int index);
    // Per-nozzle process P8 (owner bug F): select the page titled `title` again when something rebuilt the page list and
    // left another page shown.
    void select_page_by_title(const wxString& title);
    // Per-nozzle process P9 (the owner's P8 bug: a nozzle diameter change on Extruder 2/3/4 jumped back to Extruder 1).
    // While a page is held, every rebuild of the page list (rebuild_page_tree) lands on it instead of on whatever the tab
    // control shows. release_page() shows it now and once more after the pending events (a modal dialog or a CallAfter'd
    // refresh can still rebuild), then stops holding. Holds nest.
    void hold_page(const wxString& title);
    void release_page();
    const wxString& held_page() const { return m_held_page; }

	void			create_line_with_widget(ConfigOptionsGroup* optgroup, const std::string& opt_key, const std::string& path, widget_t widget);
	wxSizer*		compatible_widget_create(wxWindow* parent, PresetDependencies &deps);
	void 			compatible_widget_reload(PresetDependencies &deps);
	void			load_key_value(const std::string& opt_key, const boost::any& value, bool saved_value = false);

	//BBS: GUI refactor
	// return true if cancelled
	bool			tree_sel_change_delayed(wxCommandEvent& event);
	void			on_presets_changed();
	void			build_preset_description_line(ConfigOptionsGroup* optgroup);
	void			update_preset_description_line();
	void			update_frequently_changed_parameters();
	void			set_tooltips_text();

    ConfigManipulation m_config_manipulation;
    ConfigManipulation get_config_manipulation();
    friend class EditGCodeDialog;
};

class TabPrint : public Tab
{
protected:
    // Per-nozzle process P5: the sizes of a process split by nozzle size.
    std::vector<double> nozzle_size_choices() const override;
    bool                nozzle_size_has_all() const override { return false; }
public:
	//BBS: GUI refactor
	TabPrint(ParamsPanel* parent, Preset::Type type = Preset::TYPE_PRINT) :
        Tab(parent, _(L("Process")), type) {}
	~TabPrint() {}

	void		build() override;
	void		reload_config() override;
	void		update_description_lines() override;
	void		toggle_options() override;
	void		update() override;
	// An object, part or height range changed its own settings, or objects came or went: the fields that depend on them.
	void		on_object_configs_changed();
	void		clear_pages() override;
	void		msw_rescale() override;
	void		sys_color_changed() override;
	bool 		supports_printer_technology(const PrinterTechnology tech) const override { return tech == ptFFF; }
	// Per-nozzle process P2: the Speed page header's note lists the filaments on each nozzle; refresh it after a
	// filament's nozzle assignment changed.
	void		refresh_nozzle_header() { refresh_nozzle_controls(); refresh_tool_selector(); }
	void		update_frequent_page() override;

	// Per-nozzle process P8: the [Plate] [T1 0.4] [T2 0.6] ... selector that leads the Process tab. Selecting a tool shows its
	// own process profile in the preset combo and on every page (PresetBundle::begin_nozzle_tool_view).
	void		refresh_tool_selector();
	// Show the Plate (-1) or tool `extruder`'s profile. False when the printer takes no per-tool processes.
	// P9: `extruder` is a tool index (extruders, then H2C rack slots: PresetBundle::nozzle_tool_ref).
	bool		show_tool(int extruder);
	// Per-nozzle process P9 (owner bug from P8): the tool shown, by id ("T3", "T2.3"; empty = Plate), so a refresh that has
	// to show the Plate (a nozzle size changed) can show the same tool again afterwards when it still exists.
	std::string	shown_tool_id() const;
	void		show_tool_by_id(const std::string& id);

protected:
	// The "Frequent" page as build() made it (none on the Process tab), and the rows it has now.
	std::vector<ConfigOptionsGroupShp>	m_default_frequent;
	FrequentPage						m_frequent_rows;

private:
	// Per-nozzle process P8.
	wxPanel*				m_tool_panel        = nullptr;
	wxBoxSizer*				m_tool_row          = nullptr;
	// Nozzle strip design 4.4: [Plate] [0.4 Std L] [0.4 Std R1-R5] ... chips, wrapping onto a second row.
	NozzleChipRow*			m_tool_chips        = nullptr;
	ScalableButton*			m_tool_expand_btn   = nullptr; // "Process per nozzle...", in the preset row
	Button*					m_tool_collapse_btn = nullptr; // P9: "Use one process", the way back
	ScalableButton*			m_tool_collapse_icon = nullptr; // the same where its text does not fit beside the chips
	void					fit_tool_row();
	void					use_one_process();
	bool					tool_sizes_mixed() const;
	wxStaticText*			m_tool_note         = nullptr;
	std::vector<wxString>	m_tool_labels;
	// Per-nozzle process P9: the tool (PresetBundle tool index: extruders, then rack slots) of each selector entry after Plate.
	std::vector<size_t>		m_tool_ids;
	bool					m_tools_expanded    = false; // the user opened the selector on a printer whose tools all match
	bool					m_tool_marks_shown  = false; // the plate-wide fields carry the "(Plate)" mark
	void					create_tool_selector();
	// Lays the selector out; with header_changed (something shown or hidden, the chips' height changed) the ParamsPanel and
	// the sidebar too, as the Global / Objects switch does.
	void					relayout_tool_selector(bool header_changed);
	std::vector<wxString>	tool_selector_labels() const;
	bool					tool_selector_expanded() const;
	// On Plate (selector open): the per-tool fields are greyed out. On a tool: the plate-wide fields carry "(Plate)".
	void					apply_tool_field_states();
	void					mark_plate_fields(bool on);

	ogStaticText*	m_recommended_thin_wall_thickness_description_line = nullptr;
	ogStaticText*	m_top_bottom_shell_thickness_explanation = nullptr;

	// EdgeSlicer, Fine detail P1: "= x mm on this nozzle" for the percent keys of the Thin features group.
	wxStaticText*	m_fine_detail_note = nullptr;
	wxSizer*		fine_detail_note_create_widget(wxWindow* parent);
	void			update_fine_detail_note();

	// Ultra (support sets): the "Support set" row at the top of the Support page. A support set
	// is not a preset - Apply copies its values into the edited process settings through
	// Tab::load_config(), so the preset shows as modified exactly like a hand edit.
	// docs/superpowers/plans/2026-09-02-support-sets-and-groups.md, Stage 1.
	// Apply and Groups are text buttons in the fork's own style; Edit / Save / Delete are the
	// slicer's own preset-row icons (pencil / floppy disk / minus), so the row reads the way the
	// preset combo above it does. Renaming a set is "save it under another name", so there is no
	// Rename button any more.
	ComboBox*		m_support_set_combo   = nullptr;
	Button*			m_support_set_apply   = nullptr;
	ScalableButton*	m_support_set_edit    = nullptr;
	ScalableButton*	m_support_set_save    = nullptr;
	ScalableButton*	m_support_set_delete  = nullptr;
	Button*			m_support_set_groups  = nullptr;
	wxStaticText*	m_support_set_note     = nullptr;
	// Set names in combo order; index 0 of the combo is the "- none -" entry and has no name.
	std::vector<std::string> m_support_set_names;
	// True while the Support page is the active one, so the folder is rescanned on the way in
	// rather than on every update().
	bool			m_support_set_page_was_active = false;

	wxSizer*	support_set_create_widget(wxWindow* parent);
	void		support_set_reload_list(const std::string& select_name = std::string());
	void		support_set_update_buttons();
	void		update_optional_rows() override;
	std::string	support_set_selected_name() const;
	void		support_set_set_note(const wxString& text, bool is_warning);
	// filament_type / filament_soluble of the loaded filaments, for the interface-filament
	// resolution. Empty when there is no preset bundle yet.
	DynamicPrintConfig support_set_filament_config() const;

	void		on_support_set_apply();
	void		on_support_set_edit();
	void		on_support_set_save_as();
	void		on_support_set_delete();
	void		on_support_set_groups();

	// "Use Bambu defaults" (Multimaterial page, Prime tower group; tests/design_prime_tower_menu_rework.md 5).
	// A labelled widget-only row (no option), like the Extruder page's "Nozzles in this project" row. get_line(opt_key)
	// cannot find a row without an option, so tower_defaults_line() looks it up by its label on the active page.
	// The keys and values are libslic3r/PrimeTowerDefaults; applying goes through Tab::load_config(), so the changed rows
	// show as modified with their revert arrows, exactly like hand edits.
	// Weak: switching pages destroys the page's controls without going through clear_pages().
	wxWeakRef<wxWindow> m_tower_defaults_btn;
	wxSizer*	tower_defaults_create_widget(wxWindow* parent);
	// Style and size of the button: the label's width (DPI-scaled, translation-safe), at least the option fields' width.
	void		tower_defaults_size_button();
	Line*		tower_defaults_line();
	// The Bambu system process the values come from: the edited preset's system parent, else the printer's
	// default_print_profile. nullptr when neither is a system preset.
	const Preset* tower_defaults_source() const;
	// Shows the row on a Bambu printer with the tower on, and enables the button when it can act.
	void		tower_defaults_update_row();
	void		on_tower_defaults();
};

class TabPrintModel : public TabPrint
{
public:
	//BBS: GUI refactor
	TabPrintModel(ParamsPanel* parent, std::vector<std::string> const & keys);
	~TabPrintModel() {}

	void build() override;

	void set_model_config(std::map<ObjectBase *, ModelConfig *> const & object_configs);

	bool has_model_config() const { return !m_object_configs.empty(); }

	void update_model_config();

	virtual void reset_model_config();

	bool has_key(std::string const &key);

	const std::vector<std::string>* own_settings() const override { return &m_all_keys; }

protected:
	virtual void    activate_selected_page(std::function<void()> throw_if_canceled);

	virtual void    on_value_change(const std::string& opt_key, const boost::any& value) override;

	virtual void    notify_changed(ObjectBase * object) = 0;
	// The object config behind an entry's own config (a part's object), or nullptr.
	virtual const DynamicPrintConfig* parent_object_config(ObjectBase* /*entry*/) const { return nullptr; }

	virtual void	reload_config();

	virtual void	update_custom_dirty() override;
	virtual void	add_view_exceptions(std::set<std::string>& keys) override;

protected:
	std::vector<std::string> m_keys;
	PresetCollection m_prints;
	Tab * m_parent_tab;
	std::map<ObjectBase *, ModelConfig *> m_object_configs;
	std::vector<std::string> m_all_keys;
	std::vector<std::string> m_null_keys;
	bool m_back_to_sys = false;
};


class TabPrintPlate : public TabPrintModel
{
public:
	//BBS: GUI refactor
	TabPrintPlate(ParamsPanel* parent);
	~TabPrintPlate() {}
	void build() override;
	void reset_model_config() override;
	int show_spiral_mode_settings_dialog(bool is_object_config) { return m_config_manipulation.show_spiral_mode_settings_dialog(is_object_config); }

protected:
	virtual void    on_value_change(const std::string& opt_key, const boost::any& value) override;
	virtual void    notify_changed(ObjectBase* object) override;
	virtual void	update_custom_dirty() override;
};

class TabPrintObject : public TabPrintModel
{
public:
	//BBS: GUI refactor
	TabPrintObject(ParamsPanel* parent);
	~TabPrintObject() {}
protected:
	virtual void    notify_changed(ObjectBase * object) override;
};

class TabPrintPart : public TabPrintModel
{
public:
	//BBS: GUI refactor
	TabPrintPart(ParamsPanel* parent);
	~TabPrintPart() {}
protected:
	virtual void    notify_changed(ObjectBase * object) override;
	const DynamicPrintConfig* parent_object_config(ObjectBase* entry) const override;
};

class TabPrintLayer : public TabPrintModel
{
public:
	//BBS: GUI refactor
	TabPrintLayer(ParamsPanel* parent);
	~TabPrintLayer() {}
protected:
	virtual void    notify_changed(ObjectBase* object) override;
	virtual void    update_custom_dirty() override;
};

class TabFilament : public Tab
{
private:
	ogStaticText*	m_volumetric_speed_description_line {nullptr};
	ogStaticText*	m_cooling_description_line {nullptr};
    // Bambu Studio 02.09.01.70: the Cooling page's group of the standard and of the optional (H3C left) auxiliary fan.
    ConfigOptionsGroupShp m_aux_fan_standard_optgroup;
    ConfigOptionsGroupShp m_aux_fan_optional_optgroup;

    // Per-nozzle process P5: the Nozzle size switch. While a size is selected the Filament pages' fields read and
    // write m_size_view, a copy of the edited preset with that size's values applied; an edit is stored as the
    // size's value in filament_nozzle_variants of the preset itself.
    std::unique_ptr<DynamicPrintConfig> m_size_view;
    std::vector<std::string>            m_size_locked; // fields of the active page locked by the size view
    std::vector<double> nozzle_size_choices() const override;
    void                after_flow_variant_view_refresh() override;
    bool                on_nozzle_size_value_change(const std::string& opt_key) override;
#ifdef EDGE_PYTHON_PLUGINS
    bool                shows_nozzle_size_view() const override;
#endif
    void                adjust_options_list() override;
    void                rebuild_size_view();
    // The flow mode the page shows (fvtStandard / fvtHighFlow), -1 in Both.
    int                 size_view_flow_mode() const;
    void                update_adaptive_flow_table(); // Edge
    // The "Values per nozzle" line: a summary of every value and the table (FilamentNozzleValuesDialog).
    wxStaticText*       m_nozzle_values_note {nullptr};
    wxSizer*            nozzle_values_create_widget(wxWindow* parent);
    void                edit_nozzle_values_table(wxWindow* parent);
    // The printer's tools as it labels them: "T1", "T2"; "T1 (Left)" on Bambu's two-extruder machines.
    std::vector<wxString> printer_tool_labels() const;

    PageShp         add_filament_overrides_page();
    void            update_filament_overrides_page(const DynamicPrintConfig* printers_config);
	void 			update_volumetric_flow_preset_hints();

    std::map<std::string, ::CheckBox*> m_overrides_options;

    // Under Price: which price slicing uses (yours from Filament prices, or the preset's) and why.
    wxStaticText*   m_price_note {nullptr};
    wxSizer*        price_note_create_widget(wxWindow* parent);

    // Under Color: the colour make-up of the slot being edited (multi-colour P2, read only; Edit... opens the editor).
    wxStaticText*   m_makeup_note {nullptr};
    wxSizer*        makeup_create_widget(wxWindow* parent);

public:
	//BBS: GUI refactor
	TabFilament(ParamsPanel* parent) :
		Tab(parent, _(L("Filament")), Slic3r::Preset::TYPE_FILAMENT) {}
	~TabFilament() {}

	void		build() override;
	void		reload_config() override;
	void		update_description_lines() override;
	void		toggle_options() override;
	void		update() override;
	void		clear_pages() override;
    // Refreshes the line under Price (also called when your filament prices change).
    void        update_price_note();
    void        update_makeup_note();
    void        update_nozzle_values_note();
	bool 		supports_printer_technology(const PrinterTechnology tech) const override { return tech == ptFFF; }

    const std::string&	get_custom_gcode(const t_config_option_key& opt_key) override;
    void				set_custom_gcode(const t_config_option_key& opt_key, const std::string& value) override;
};

class TabPrinter : public Tab
{
private:
	bool		m_use_silent_mode = false;
	void		append_option_line(ConfigOptionsGroupShp optgroup, const std::string opt_key);
	bool		m_rebuild_kinematics_page = false;
	void        update_input_shaper_menu(GCodeFlavor flavor);

	ogStaticText*	m_fff_print_host_upload_description_line {nullptr};
	ogStaticText*	m_sla_print_host_upload_description_line {nullptr};

    std::vector<PageShp>			m_pages_fff;
    std::vector<PageShp>			m_pages_sla;

    wxBoxSizer*         m_presets_sizer                 {nullptr};
    // Under Time cost: which machine rate slicing uses (yours from Costs, or the preset's) and why.
    wxStaticText*       m_rate_note                     {nullptr};
    wxSizer*            rate_note_create_widget(wxWindow* parent);
    // Under Machine start / end G-code: the "Startup sound" / "Ending sound" buttons, each shown when
    // that G-code has an M1006 tune. Index 0 = start, 1 = end.
    wxWindow*           m_sound_btn[2]                  {nullptr, nullptr};
    wxStaticText*       m_sound_note[2]                 {nullptr, nullptr};
    wxSizer*            sound_create_widget(wxWindow* parent, bool end);
    void                update_sound_widgets();
    void                update_optional_rows() override;
    void                edit_sound(bool end);
    // Printer G-code sync PR 3: at the top of Machine G-code, for a printer that is not linked to a system printer
    // (detached, Create Printer): the closest system printer and "Link to system printer".
    wxStaticText*       m_gcode_link_status             {nullptr};
    wxWindow*           m_gcode_link_button             {nullptr};
    std::string         m_gcode_link_signature; // of the texts the candidates were found for
    std::vector<GcodeSync::AttachCandidate> m_gcode_link_candidates;
    wxSizer*            gcode_link_create_widget(wxWindow* parent);
    void                update_gcode_link_widget();
    // Per-nozzle process P5: under each extruder's Rack nozzle diameters, what is wrong with the text (or nothing).
    std::map<size_t, std::pair<wxWeakRef<wxTextCtrl>, wxWeakRef<wxStaticText>>> m_rack_controls; // extruder -> (text box, problem)
    void                update_rack_error(size_t extruder, const std::string& text);
    void                update_rack_controls(size_t extruder);
    // Per-nozzle process P7: Extruder N's "Nozzle size in this project" picker (project key nozzle_diameter_override).
    std::map<size_t, wxWeakRef<ComboBox>> m_project_size_controls; // extruder -> picker
    // Per-nozzle process P9: Extruder N's "Rack nozzles in this project" box (project key extruder_rack_nozzle_override).
    std::map<size_t, std::pair<wxWeakRef<wxTextCtrl>, wxWeakRef<wxStaticText>>> m_project_rack_controls; // extruder -> (text box, problem)
    void                update_project_rack(size_t extruder);
    void                update_project_rack_error(size_t extruder, const std::string& text);
public:
    // Show the project's nozzle sizes in the Extruder N pickers (after the sidebar or a printer sync changed them).
    void                update_project_nozzle_sizes();
private:
    void                update_project_nozzle_size(size_t extruder);
    std::vector<double> project_size_choices() const;
public:
	ScalableButton*	m_reset_to_filament_color = nullptr;

	size_t		m_extruders_count;
	size_t		m_extruders_count_old = 0;
	size_t		m_initial_extruders_count;
	size_t		m_sys_extruders_count;
	size_t		m_cache_extruder_count = 0;

    PrinterTechnology               m_printer_technology = ptFFF;

	//BBS: GUI refactor
    TabPrinter(ParamsPanel* parent) :
        Tab(parent, _L("Machine"), Slic3r::Preset::TYPE_PRINTER) {}
	~TabPrinter() {}

	void		build() override;
    void		build_fff();
    void		build_sla();
	void		reload_config() override;
	void		activate_selected_page(std::function<void()> throw_if_canceled) override;
	void		clear_pages() override;
    // Refreshes the line under Time cost (also called when your costs change).
    void        update_rate_note();
	void		toggle_options() override;
    void		update() override;
    void		update_fff();
    void		update_sla();
    void        update_pages(); // update m_pages according to printer technology
	void        on_gcode_flavor_changed();
	// EdgeSlicer Bed leveling tool: a tool was picked; offer to update a custom start G-code that cannot read it.
	void        on_bed_leveling_tool_changed();
	void		extruders_count_changed(size_t extruders_count);
	PageShp		build_kinematics_page();
	void		build_unregular_pages(bool from_initial_build = false);
	void		on_preset_loaded() override;
	void		init_options_list() override;
	void		msw_rescale() override;
	bool 		supports_printer_technology(const PrinterTechnology /* tech */) const override { return true; }

	wxSizer*	create_bed_shape_widget(wxWindow* parent);
	void		cache_extruder_cnt(const DynamicPrintConfig* config = nullptr);
	bool		apply_extruder_cnt_from_cache();
	// Rebuilds the extruder pages when the per-variant slots they edit have moved (another nozzle flow type).
	void		update_extruder_variant_pages();
	// The copy button of the extruder pages: shown on them when the printer has another extruder.
	void		update_extruder_sync_button();
	void		sync_extruder_settings();

private:
	// The extruder of the open page, -1 when that is not an extruder page or the printer has no other extruder.
	int			active_extruder_page() const;
	// A printer in the per-extruder-variant layout keeps one retraction value per (extruder, variant) slot;
	// each extruder page edits the slot the slicer reads for that extruder (printer_extruder_variant_value_index).
	size_t		extruder_field_index(const std::string &key, size_t extruder_idx) const;
	std::vector<size_t> extruder_variant_sources() const;
	// (key index, extruder, slot) of every extruder field bound to a slot other than its extruder index.
	std::vector<size_t> extruder_field_layout() const;
	std::vector<size_t> m_variant_sources;
	std::vector<size_t> m_extruder_field_layout;
};

class TabSLAMaterial : public Tab
{
public:
	//BBS: GUI refactor
    TabSLAMaterial(ParamsPanel* parent) :
		Tab(parent, _(_devL("Material Settings")), Slic3r::Preset::TYPE_SLA_MATERIAL) {}
    ~TabSLAMaterial() {}

	void		build() override;
	void		reload_config() override;
	void		toggle_options() override;
	void		update() override;
    void		init_options_list() override;
	bool 		supports_printer_technology(const PrinterTechnology tech) const override { return tech == ptSLA; }
};

class TabSLAPrint : public Tab
{
public:
	//BBS: GUI refactor
    TabSLAPrint(ParamsPanel* parent) :
        Tab(parent, _(L("Process Settings")), Slic3r::Preset::TYPE_SLA_PRINT) {}
    ~TabSLAPrint() {}

	ogStaticText* m_support_object_elevation_description_line = nullptr;

    void		build() override;
	void		reload_config() override;
	void		update_description_lines() override;
	void		toggle_options() override;
    void		update() override;
	void		clear_pages() override;
	bool 		supports_printer_technology(const PrinterTechnology tech) const override { return tech == ptSLA; }
};

// Deletes a user preset that is not the selected one of its collection (the selected one goes through
// Tab::delete_preset): cloud sync flag, discards edits when it was the edited one, removes its files.
// When it is the selected preset, selected_preset_name becomes the next visible preset for the caller
// to select. Filament and process presets (moved out of CreatePresetsDialog.cpp, where the filament
// editor uses it). Returns false when it was not deleted.
bool delete_user_preset_by_name(Preset::Type type, std::string delete_preset_name, std::string &selected_preset_name);

} // GUI
} // Slic3r

#endif /* slic3r_Tab_hpp_ */
