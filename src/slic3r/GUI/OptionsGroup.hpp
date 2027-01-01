#ifndef slic3r_OptionsGroup_hpp_
#define slic3r_OptionsGroup_hpp_

#include <wx/stattext.h>
#include <wx/settings.h>

#include <map>
#include <functional>

#include "libslic3r/Config.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/SettingsView.hpp"

#include "Field.hpp"
#include "I18N.hpp"

// Translate the ifdef 
#ifdef __WXOSX__
    #define wxOSX true
#else
    #define wxOSX false
#endif

#define BORDER(a, b) ((wxOSX ? a : b))

namespace Slic3r { namespace GUI {

// Thrown if the building of a parameter page is canceled.
class UIBuildCanceled : public std::exception {};
class OG_CustomCtrl;

/// Widget type describes a function object that returns a wxWindow (our widget) and accepts a wxWidget (parent window).
using widget_t = std::function<wxSizer*(wxWindow*)>;//!std::function<wxWindow*(wxWindow*)>;

/// Wraps a ConfigOptionDef and adds function object for creating a side_widget.
struct Option {
	ConfigOptionDef			opt { ConfigOptionDef() };
	t_config_option_key		opt_id;//! {""};
    widget_t				side_widget {nullptr};
    bool					readonly {false};

	bool operator==(const Option& rhs) const {
		return  (rhs.opt_id == this->opt_id);
	}

	Option(const ConfigOptionDef& _opt, t_config_option_key id) :
		opt(_opt), opt_id(id) {}
};
using t_option = std::unique_ptr<Option>;	//!

/// Represents option lines
class Line : public UndoValueUIManager
{
	bool		m_is_separator{ false };
public:
    wxString	label;
    wxString	label_tooltip;
    // Why the line's field is greyed; shown above the label's tooltip and over the greyed field. Empty = nothing to say.
    wxString	grey_note;
	std::string	label_path;
    bool        undo_to_sys{false}; // BBS: object config
    bool        toggle_visible{true}; // BBS: hide some line
    // EdgeSlicer settings views: the level a widget-only row (no option) shows from; comSimple (every
    // level) unless set. A row with options takes its first option's mode instead (line_mode()).
    ConfigOptionMode widget_mode{comSimple};
    // The key the Custom settings view hides this row by where that is no longer its first option's (an object tab
    // dropped that option); empty otherwise. See line_view_key().
    std::string	view_key;

    size_t		full_width {0}; 
    widget_t	widget {nullptr};
    std::function<wxWindow*(wxWindow*)>	near_label_widget{ nullptr };
	wxWindow*	near_label_widget_win {nullptr};
    wxStaticText* label_widget {nullptr};
    wxSizer*	widget_sizer {nullptr};
    wxSizer*	extra_widget_sizer {nullptr};
    //BBS: export the extra colume widget
    wxWindow*	extra_widget_win {nullptr};
    //BBS: add api to get the first option's key
    // A line made only of widgets (a description, a button row) has no option: hand back an
    // empty key instead of reading past the end, which crashed the first time such a line sat
    // alone in its group (Tab::decorate -> Page::get_line on page activation).
    const std::string& get_first_option_key() const {
        static const std::string none;
        return m_options.empty() ? none : m_options[0].opt_id;
    }

    void append_option(const Option& option) {
        m_options.push_back(option);
    }
	void append_widget(const widget_t widget) {
		m_extra_widgets.push_back(widget);
    }
	Line(wxString label, wxString tooltip) :
		label(_(label)), label_tooltip(_(tooltip)) {}
	Line() : m_is_separator(true) {}

    void set_label(const wxString& new_label) {
        label = new_label;
        if (label_widget != nullptr) {
            label_widget->SetLabel(label + (label.IsEmpty() ? "" : ": "));
            label_widget->Refresh();
        }
    }

	bool is_separator() const { return m_is_separator; }
	bool has_only_option(const std::string& opt_key) const { return m_options.size() == 1 && m_options[0].opt_id == opt_key; }
    // A widget row has no Field, so the Line holds its label colour, undo icons and search highlight.
    // Narrower than UndoValueUIManager::has_undo_ui(), which it hides on purpose: a widget row shows
    // the icons only when the group can revert it without a Field, that is a list kept as one value
    // (gui_flags "serialized"). Other custom widgets own their revert behavior.
    bool has_undo_ui() const {
        return UndoValueUIManager::has_undo_ui() &&
            (!widget || (m_options.size() == 1 && m_options.front().opt.gui_flags == "serialized"));
    }

    const std::vector<widget_t>&	get_extra_widgets() const {return m_extra_widgets;}
    const std::vector<Option>&		get_options() const { return m_options; }

private:
	std::vector<Option>		m_options;//! {std::vector<Option>()};
    std::vector<widget_t>	m_extra_widgets;//! {std::vector<widget_t>()};
};

// Whether a line is a legend line (its first option is a legend); false for a line with no option (a widget-only row).
bool line_is_legend(const Line& line);
// The mode from which a line is shown: its first option's mode; comSimple (every mode) for a widget-only row.
ConfigOptionMode line_mode(const Line& line);
// The first option's key, or nullptr for a line with no option (a widget-only row or a separator).
const t_config_option_key* line_first_option_id(const Line& line);
// The ids of a line's options ("key" or "key#index"); empty for a widget-only row or a separator.
std::vector<std::string> line_option_ids(const Line& line);
// The key the Custom settings view hides a row by: its first option's, without "#index". Empty for a widget-only row.
std::string line_view_key(const Line& line);
// The filter of a plain level (Basic / Advanced / Developer, no settings view): today's `mode <= level`.
inline ViewFilter view_filter_for_level(ConfigOptionMode mode) { ViewFilter f; f.level = mode; return f; }

using column_t = std::function<wxWindow*(wxWindow* parent, const Line&)>;

using t_optionfield_map = std::map<t_config_option_key, t_field>;
using t_opt_map = std::map< std::string, std::pair<std::string, int> >;

class OptionsGroup {
public:
    const bool staticbox{true};
    bool split_multi_line{false};
    bool option_label_at_right{false};
    // BBS: new layout
    wxWindow *     stb{ nullptr };
    const wxString  icon;
    const wxString  title;
    // The title is a name the user gave: shown as it is, not translated.
    bool            own_title{ false };
    wxString        shown_title() const;
    size_t			label_width = 20 ;// {200};
    wxSizer*		sizer {nullptr};
	OG_CustomCtrl*  custom_ctrl{ nullptr };
	int				ctrl_horiz_alignment{ wxALIGN_LEFT};
    column_t		extra_column {nullptr};
    t_change		m_on_change { nullptr };
	// To be called when the field loses focus, to assign a new initial value to the field.
	// Used by the relative position / rotation / scale manipulation fields of the Object Manipulation UI.
    t_kill_focus    m_fill_empty_value { nullptr };
	std::function<DynamicPrintConfig()>	m_get_initial_config{ nullptr };
	std::function<DynamicPrintConfig()>	m_get_sys_config{ nullptr };
	std::function<bool()>	have_sys_config{ nullptr };

    std::function<void(wxWindow* win)> rescale_extra_column_item { nullptr };
    std::function<void(wxWindow* win)> rescale_near_label_widget { nullptr };

    std::function<void(const t_config_option_key& opt_key)> edit_custom_gcode { nullptr };

    // The section's name in the Custom settings view's file (libslic3r/CustomView.hpp), set by Page::new_optgroup().
    std::string     view_key;
    // Opens the settings view's menu over `where`, for a row or (nullptr) the section. False: there is none to open.
    std::function<bool(const Line* line, wxWindow* where)> m_on_view_menu { nullptr };
    // Whether that menu would open now.
    std::function<bool()> m_has_view_menu { nullptr };
    // Set by Page::new_optgroup() for a section with a title: it can be folded to that title (libslic3r/SettingsFolds.hpp).
    // Asked each time, since the tabs of the sidebar share their folds.
    std::function<bool()> m_is_folded { nullptr };
    std::function<void()> m_on_fold_click { nullptr };
    // How many of the section's settings are changed; a folded title says so.
    std::function<int()>  m_changed_count { nullptr };
    
    wxFont			sidetext_font {wxSystemSettings::GetFont(wxSYS_DEFAULT_GUI_FONT) };
    wxFont			label_font {wxSystemSettings::GetFont(wxSYS_DEFAULT_GUI_FONT) };
	int				sidetext_width{ -1 };
	int				sublabel_width{ -1 };

    /// Returns a copy of the pointer of the parent wxWindow.
    /// Accessor function is because users are not allowed to change the parent
    /// but defining it as const means a lot of const_casts to deal with wx functions.
    inline wxWindow* parent() const { return m_parent; }

    wxWindow*   ctrl_parent() const;

	void		append_line(const Line& line);
	// create controls for the option group
	void		activate_line(Line& line);
	//BBS: get line for opt_key
	Line* get_line(const std::string& opt_key);

	// create all controls for the option group from the m_lines
	bool		activate(std::function<void()> throw_if_canceled = [](){}, int horiz_alignment = wxALIGN_LEFT);
	// delete all controls from the option group
	void		clear(bool destroy_custom_ctrl = false);

    Line		create_single_option_line(const Option& option, const std::string& path = std::string()) const;
    void		append_single_option_line(const Option& option, const std::string& path = std::string()) { append_line(create_single_option_line(option, path)); }
	void		append_separator();

    // return a non-owning pointer reference 
    inline Field*	get_field(const t_config_option_key& id) const{
							if (m_fields.find(id) == m_fields.end()) return nullptr;
							return m_fields.at(id).get();
    }

	bool			set_value(const t_config_option_key& id, const boost::any& value, bool change_event = false) {
							if (m_fields.find(id) == m_fields.end()) return false;
							m_fields.at(id)->set_value(value, change_event);
							return true;
    }
	boost::any		get_value(const t_config_option_key& id) {
							boost::any out; 
    						if (m_fields.find(id) == m_fields.end()) ;
							else 
								out = m_fields.at(id)->get_value();
							return out;
    }

	void			show_field(const t_config_option_key& opt_key, bool show = true);
	void			hide_field(const t_config_option_key& opt_key) {  show_field(opt_key, false);  }

	void enable_field(const t_config_option_key& opt_key, bool enable = true);
    void disable_field(const t_config_option_key& opt_key) { enable_field(opt_key, false); }

	void			set_name(const wxString& new_name);

	inline void		enable() { for (auto& field : m_fields) field.second->enable(); }
    inline void		disable() { for (auto& field : m_fields) field.second->disable(); }
	void			set_grid_vgap(int gap) { m_grid_sizer->SetVGap(gap); }

    void            clear_fields_except_of(const std::vector<std::string> left_fields);

    void            hide_labels() { label_width = 0; }

	OptionsGroup(wxWindow *_parent, const wxString &title, const wxString &icon, bool is_tab_opt = false, 
                    column_t extra_clmn = nullptr);
	~OptionsGroup() { clear(true); }

    wxGridSizer*        get_grid_sizer() { return m_grid_sizer; }
	const std::vector<Line>& get_lines() const { return m_lines; }
	bool				is_legend_line();
	// if we have to set the same control alignment for different option groups, 
    // we have to set same max contrtol width to all of them
	void				set_max_win_width(int max_win_width);

	bool				is_activated() { return sizer != nullptr; }

protected:
	std::map<t_config_option_key, Option>	m_options;
    wxWindow*				m_parent {nullptr};
    std::vector<ConfigOptionMode>           m_options_mode;
    std::vector<wxWindow*>                  m_extra_column_item_ptrs;

    std::vector<Line>                       m_lines;

    /// Field list, contains unique_ptrs of the derived type.
    /// using types that need to know what it is beyond the public interface 
    /// need to cast based on the related ConfigOptionDef.
    t_optionfield_map		m_fields;
    bool					m_disabled {false};
    wxGridSizer*			m_grid_sizer {nullptr};
    // The Custom settings view took this section of widgets off the page shown.
    bool					m_hidden_by_view {false};
	// "true" if option is created in preset tabs
	bool					m_use_custom_ctrl{ false };

	// "true" if control should be created on custom_ctrl
	bool					m_use_custom_ctrl_as_parent { false };

	// This panel is needed for correct showing of the ToolTips for Button, StaticText and CheckBox
	// Tooltips on GTK doesn't work inside wxStaticBoxSizer unless you insert a panel 
	// inside it before you insert the other controls.
#if 0//#ifdef__WXGTK__
	wxPanel*				m_panel {nullptr};
#endif /* __WXGTK__ */

    /// Generate a wxSizer or wxWindow from a configuration option
    /// Precondition: opt resolves to a known ConfigOption
    /// Postcondition: fields contains a wx gui object.
	const t_field&		build_field(const t_config_option_key& id, const ConfigOptionDef& opt);
	const t_field&		build_field(const t_config_option_key& id);
	const t_field&		build_field(const Option& opt);

    virtual void		on_kill_focus(const std::string& opt_key) {};
	virtual void		on_change_OG(const t_config_option_key& opt_id, const boost::any& value);
	virtual void		back_to_initial_value(const std::string& opt_key) {}
	virtual void		back_to_sys_value(const std::string& opt_key) {}

public:
	static wxString		get_url(const std::string& path_end);
	static bool			launch_browser(const std::string& path_end);
};

class ConfigOptionsGroup: public OptionsGroup {
public:
	ConfigOptionsGroup(	wxWindow* parent, const wxString& title, const wxString& icon, DynamicPrintConfig* config = nullptr, 
						bool is_tab_opt = false, column_t extra_clmn = nullptr) :
		OptionsGroup(parent, title, icon, is_tab_opt, extra_clmn), m_config(config) {}
	ConfigOptionsGroup(	wxWindow* parent, const wxString& title, DynamicPrintConfig* config = nullptr, 
						bool is_tab_opt = false, column_t extra_clmn = nullptr) :
		ConfigOptionsGroup(parent, title, wxEmptyString, config, is_tab_opt, extra_clmn) {}
	ConfigOptionsGroup(	wxWindow* parent, const wxString& title, ModelConfig* config, 
						bool is_tab_opt = false, column_t extra_clmn = nullptr) :
		OptionsGroup(parent, title, wxEmptyString, is_tab_opt, extra_clmn), m_config(&config->get()), m_modelconfig(config) {}
	ConfigOptionsGroup(	wxWindow* parent) :
		OptionsGroup(parent, wxEmptyString, wxEmptyString, true, nullptr) {}

	const wxString& config_category() const throw() { return m_config_category; }
	int config_type() const throw() { return m_config_type; }
	const t_opt_map&   opt_map() const throw() { return m_opt_map; }

	void 		set_config_category_and_type(const wxString &category, int type) { m_config_category = category; m_config_type = type; }
    void        set_config(DynamicPrintConfig* config) {
		m_config = config; m_modelconfig = nullptr; }
	const DynamicPrintConfig* get_config() const { return m_config; }
	Option		get_option(const std::string& opt_key, int opt_index = -1);
	bool        set_option_index(const std::string& opt_key, int opt_index);
	Line		create_single_option_line(const std::string& title, const std::string& path = std::string(), int idx = -1) /*const*/{
		Option option = get_option(title, idx);
		return OptionsGroup::create_single_option_line(option, path);
	}
	Line		create_single_option_line(const Option& option, const std::string& path = std::string()) const {
		return OptionsGroup::create_single_option_line(option, path);
	}
	void		append_single_option_line(const Option& option, const std::string& path = std::string())	{
		OptionsGroup::append_single_option_line(option, path);
	}
	void		append_single_option_line(const std::string title, const std::string& path = std::string(), int idx = -1)
	{
		Option option = get_option(title, idx);
		append_single_option_line(option, path);
	}
	// Whether a second row can show what this group's row does: not one with a control of its own, nor a text box that
	// fills its group.
	bool		can_copy_line(const Line& line) const;
	// Appends a copy of a row of `from`, a group of the same config. The search keeps the setting's own place.
	void		append_copy(const ConfigOptionsGroup& from, const Line& line);
	
	void		on_change_OG(const t_config_option_key& opt_id, const boost::any& value) override;
	void		back_to_initial_value(const std::string& opt_key) override;
	void		back_to_sys_value(const std::string& opt_key) override;
	void		back_to_config_value(const DynamicPrintConfig& config, const std::string& opt_key);
    void		on_kill_focus(const std::string& opt_key) override;
	void		reload_config();
    // return value shows visibility : false => all options are hidden
    void        Hide();
    void        Show(const bool show);
    // The section's rows stay away while it is folded, whatever showed them again: a change of the view or of another
    // setting, or code that shows a widget of a row itself. Its title follows.
    bool        is_folded() const { return m_is_folded && m_is_folded(); }
    void        apply_fold();
    void        update_fold_title();
    bool        is_visible(ConfigOptionMode mode) { return is_visible(view_filter_for_level(mode)); }
    bool        update_visibility(ConfigOptionMode mode) { return update_visibility(view_filter_for_level(mode)); }
    // Settings views (SettingsView.hpp): the level plus the optional Bambu key filter.
    bool        is_visible(const ViewFilter& filter);
    bool        update_visibility(const ViewFilter& filter);
    // Custom settings view: the rows it hides now because of what the user hid, without those the printer or another
    // setting hides anyway.
    std::vector<const Line*> lines_hidden_by_user(const ViewFilter& filter) const;
    void        msw_rescale();
    void        sys_color_changed();
    void        refresh();
	boost::any	config_value(const std::string& opt_key, int opt_index, bool deserialize);
	// return option value from config 
	boost::any	get_config_value(const DynamicPrintConfig& config, const std::string& opt_key, int opt_index = -1);
	// BBS: restore all pages in preset
	boost::any	get_config_value2(const DynamicPrintConfig& config, const std::string& opt_key, int opt_index = -1);
	Field*		get_fieldc(const t_config_option_key& opt_key, int opt_index);
	std::pair<OG_CustomCtrl*, bool*>	get_custom_ctrl_with_blinking_ptr(const t_config_option_key& opt_key, int opt_index/* = -1*/);

	// BBS. Change private to protected to make change_opt_value() method available to
	// its child class.
protected:
    // Reference to libslic3r config or ModelConfig::get(), non-owning pointer.
    // The reference is const, so that the spots which modify m_config are clearly
    // demarcated by const_cast and m_config_changed_callback is called afterwards.
    const DynamicPrintConfig*	m_config {nullptr};
    // If the config is modelconfig, then ModelConfig::touch() has to be called after value change.
    ModelConfig*				m_modelconfig { nullptr };
	t_opt_map					m_opt_map;
    wxString                    m_config_category;
    int                         m_config_type;

    // Change an option on m_config, possibly call ModelConfig::touch().
	void 	change_opt_value(const t_config_option_key& opt_key, const boost::any& value, int opt_index = 0);
};

// BBS. Add ExtruderOptionsGroup to change all members in vector option.
// It is designed for single extruder multiple material machine.
class ExtruderOptionsGroup : public ConfigOptionsGroup {
public:
	ExtruderOptionsGroup(wxWindow* parent, const wxString& title, const wxString& icon, DynamicPrintConfig* config = nullptr, // ORCA: add support for icons
		bool is_tab_opt = false, column_t extra_clmn = nullptr) :
		ConfigOptionsGroup(parent, title, icon, config, is_tab_opt, extra_clmn) {}

	void on_change_OG(const t_config_option_key& opt_id, const boost::any& value) override;
};

//  Static text shown among the options.
class ogStaticText :public wxStaticText{
public:
	ogStaticText() {}
	ogStaticText(wxWindow* parent, const wxString& text);
	~ogStaticText() {}

	void		SetText(const wxString& value, bool wrap = true);
	// Set special path end. It will be used to generation of the hyperlink on info page
	void		SetPathEnd(const std::string& link);
	void		FocusText(bool focus);
};

}}

#endif /* slic3r_OptionsGroup_hpp_ */
