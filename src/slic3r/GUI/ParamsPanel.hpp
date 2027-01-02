#ifndef slic3r_params_panel_hpp_
#define slic3r_params_panel_hpp_


#include <map>
#include <vector>
#include <memory>


#include <wx/artprov.h>
#include <wx/xrc/xmlres.h>
#include <wx/string.h>
#include <wx/stattext.h>
#include <wx/gdicmn.h>
#include <wx/font.h>
#include <wx/colour.h>
#include <wx/settings.h>
#include <wx/tglbtn.h>
#include <wx/bitmap.h>
#include <wx/image.h>
#include <wx/icon.h>
#include <wx/button.h>
#include <wx/timer.h>
#include <wx/wupdlock.h>
#include <wx/sizer.h>
#include <wx/statline.h>
#include <wx/scrolwin.h>
#include <wx/panel.h>

#include "wxExtensions.hpp"
#include "GUI_Utils.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/TabRailLayout.hpp"

class SwitchButton;
class StaticBox;

#define TIPS_DIALOG_BUTTON_SIZE wxSize(FromDIP(60), FromDIP(24))

namespace Slic3r {
namespace GUI {
class SettingsViewSelector;

///////////////////////////////////////////////////////////////////////////

class TipsDialog : public DPIDialog
{
private:
    bool m_show_again{false};
    std::string m_app_key;

public:
    TipsDialog(wxWindow *parent, const wxString &title, const wxString &description, std::string app_key = "");
    Button *m_confirm{nullptr};
    Button *m_cancel{nullptr};
    wxPanel *m_top_line{nullptr};
    wxStaticText *m_msg;

protected:
    void on_dpi_changed(const wxRect &suggested_rect) override;
    void on_ok(wxMouseEvent &event);
    wxBoxSizer *create_item_checkbox(wxString title, wxWindow *parent, wxString tooltip, std::string param);
};

///////////////////////////////////////////////////////////////////////////////
/// Class ParamsPanel
///////////////////////////////////////////////////////////////////////////////
class ParamsPanel : public wxPanel
{
#if __WXOSX__
    wxWindow*            m_tmp_panel;
    int                 m_size_move = -1;
#endif // __WXOSX__

	private:
        void free_sizers();
        void delete_subwindows();
        void refresh_tabs();
        int  title_width(const std::vector<wxWindow *> &without) const;
        void place_page_strips(bool icons);
        // What the icons beside the sidebar need when the sidebar is moved, folded or scrolled or a page has changed.
        void follow_page_icons();
        // The edge of the 3D view the sidebar is at now; None when it is not at one.
        TabRailLayout::Side page_icons_side() const;

	protected:
        wxBoxSizer* m_top_sizer { nullptr };
        wxBoxSizer* m_left_sizer { nullptr };
        // Edge: the space above the page that only the tabs with names need.
        wxSizerItem* m_page_gap { nullptr };
        // The pages are icons beside the sidebar now, and what those showed last.
        bool m_page_icons { false };
        TabRailLayout::Content m_page_icons_seen;
        wxBoxSizer* m_mode_sizer { nullptr };
        // // BBS: new layout
        StaticBox* m_top_panel{ nullptr };
        ScalableButton* m_process_icon{ nullptr };
        wxStaticText* m_title_label { nullptr };
        SwitchButton* m_mode_region { nullptr };
        ScalableButton *m_tips_arrow{nullptr};
        bool m_tips_arror_blink{false};
        wxStaticText* m_title_view { nullptr };
        // Basic | Advanced | Bambu (replaced the "Advance" SwitchButton; m_title_view is no longer created).
        SettingsViewSelector* m_mode_view { nullptr };
        //wxBitmapButton* m_search_button { nullptr };
        wxStaticLine* m_staticline_print { nullptr };
        //wxBoxSizer* m_print_sizer { nullptr };
        wxPanel* m_tab_print { nullptr };
        wxPanel* m_tab_print_plate { nullptr };
        wxPanel* m_tab_print_object { nullptr };
        wxStaticLine* m_staticline_print_object { nullptr };
        wxPanel* m_tab_print_part { nullptr };
        wxPanel* m_tab_print_layer { nullptr };
        wxStaticLine* m_staticline_print_part { nullptr };
        wxStaticLine* m_staticline_filament { nullptr };
        //wxBoxSizer* m_filament_sizer { nullptr };
        wxPanel* m_tab_filament { nullptr };
        wxStaticLine* m_staticline_printer { nullptr };
        //wxBoxSizer* m_printer_sizer { nullptr };
        wxPanel* m_tab_printer { nullptr };
        //wxStaticLine* m_staticline_buttons { nullptr };
        // BBS: new layout
        wxBoxSizer* m_button_sizer { nullptr };
        wxWindow* m_export_to_file { nullptr };
        wxWindow* m_import_from_file { nullptr };
        //wxStaticLine* m_staticline_middle{ nullptr };
        //wxBoxSizer* m_right_sizer { nullptr };
        wxPanel* m_page_header { nullptr };
        wxBoxSizer* m_page_header_sizer { nullptr };
        wxScrolledWindow* m_page_view { nullptr };
        wxBoxSizer* m_page_sizer { nullptr };

        ScalableButton*		m_setting_btn { nullptr };
        ScalableButton*		m_search_btn { nullptr };
        ScalableButton*		m_compare_btn { nullptr };
        ScalableButton*		m_manage_btn { nullptr };   // "Manage process presets": the Process manager

        wxBitmap m_toggle_on_icon;
        wxBitmap m_toggle_off_icon;

        wxPanel* m_current_tab { nullptr };

        bool m_has_object_config { false };

        struct Highlighter
        {
            void set_timer_owner(wxEvtHandler *owner, int timerid = wxID_ANY);
            void init(std::pair<wxWindow *, bool *>, wxWindow *parent = nullptr);
            void blink();
            void invalidate();

        private:
            wxWindow *      m_bitmap{nullptr};
            bool *         m_show_blink_ptr{nullptr};
            int            m_blink_counter{0};
            wxTimer        m_timer;
            wxWindow *      m_parent { nullptr };
        } m_highlighter;

        void OnToggled(wxCommandEvent& event);

	public:
		ParamsPanel( wxWindow* parent, wxWindowID id = wxID_ANY, const wxPoint& pos = wxDefaultPosition, const wxSize& size = wxSize( 1800,1080 ), long style = wxTAB_TRAVERSAL, const wxString& type = wxEmptyString );
		~ParamsPanel();

        void rebuild_panels();
        void create_layout();
        void size_title_bar();
        // The sidebar: what does not fit in the title bar is hidden; its buttons are in the title's right-click menu then.
        void fit_title(int width);
        bool append_hidden_buttons(wxMenu &menu);
        int  min_width() const;
        //clear the right page
        void clear_page();
        void OnActivate();
        void set_active_tab(wxPanel*tab);
        bool is_active_and_shown_tab(wxPanel*tab);
        void update_mode();
        void msw_rescale();
        // Edge: shows the sidebar's settings pages as the preference SETTING_SETTINGS_PAGES says: tabs with names, or
        // icons beside the sidebar where that is at an edge of the 3D view (else tabs too). Works on the open window: the
        // page shown and its scroll position stay.
        void update_page_strips();
        // Sets that preference and follows it. Whether the icons have an edge of the 3D view to stand at now.
        void set_page_icons(bool icons);
        bool page_icons_fit() const { return page_icons_side() != TabRailLayout::Side::None; }
        // The icons' content for the 3D view's frame, with positions on the screen; no pages when there are none to show.
        TabRailLayout::Content page_icons() const;
        void select_page(int item);
        // The menu a right-click on the page's tab opens, at the mouse in `where`.
        void show_page_menu(int item, wxWindow *where);
        void switch_to_global();
        void switch_to_object(bool with_tips = false);
        // Edge MCP: whether the Process panel's Global / Objects switch is on Objects.
        bool is_object_mode() const;

        void notify_object_config_changed();
        void switch_to_object_if_has_object_configs();

        StaticBox* get_top_panel() { return m_top_panel; }

        wxPanel* filament_panel() { return m_tab_filament; }

        wxScrolledWindow* get_paged_view() { return m_page_view;}
        wxWindow* get_page_header() { return m_page_header; }
        wxSizer* get_page_header_sizer() { return m_page_header_sizer; }
        void show_page_header(bool show);
        wxPanel*    get_current_tab() { return m_current_tab; }

};

} // GUI
} // Slic3r

#endif //slic3r_params_panel_hpp_
