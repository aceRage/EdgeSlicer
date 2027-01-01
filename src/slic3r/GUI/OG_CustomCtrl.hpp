#ifndef slic3r_OG_CustomCtrl_hpp_
#define slic3r_OG_CustomCtrl_hpp_

#include <wx/stattext.h>
#include <wx/settings.h>

#include <map>
#include <functional>
#include <string>
#include <vector>

#include "libslic3r/Config.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "AgentRegions.hpp"
#include "OptionsGroup.hpp"
#include "I18N.hpp"

// Translate the ifdef 
#ifdef __WXOSX__
    #define wxOSX true
#else
    #define wxOSX false
#endif

namespace Slic3r { namespace GUI {

// What a setting's undo icon says to the automation, by the picture drawn: "changed" (the arrow: another value than the
// saved preset's), "own value" (the arrow with a lock: an object, part, height range or plate has a value of its own), ""
// for a picture that shows nothing (the bullet, the open lock).
std::string revert_icon_state(const std::string& bitmap_name);
// "key#index" of a settings row as the tools write it: "key[index]".
std::string agent_option_key(const std::string& opt_id);

//  Static text shown among the options.
class OG_CustomCtrl :public wxPanel, public HasAgentRegions
{
    wxFont  m_font;
    int     m_v_gap;
    int     m_v_gap2;
    int     m_h_gap;
    int     m_em_unit;
    int     m_label_width{0};  // the label column
    bool    m_narrow{false};   // the page is narrower than it comes: labels wrap, a line of several options has its label above them

    wxSize  m_bmp_mode_sz;
    wxSize  m_bmp_blinking_sz;

    int     m_max_win_width{0};

    struct CtrlLine {
        wxCoord           width{ wxDefaultCoord };
        wxCoord           height{ wxDefaultCoord };
        OG_CustomCtrl*    ctrl    { nullptr };
        const Line&       og_line;

        bool draw_just_act_buttons  { false };
        bool draw_mode_bitmap       { true };
        bool is_visible             { true };
        bool is_focused             { false };
        // How the settings view shows the line; ShownNotInBambu and the ShownHidden... ones come with a chip.
        LineShow show               { LineShow::Shown };

        CtrlLine(   wxCoord         height,
                    OG_CustomCtrl*  ctrl,
                    const Line&     og_line,
                    bool            draw_just_act_buttons = false,
                    bool            draw_mode_bitmap = true);
        ~CtrlLine() { ctrl = nullptr; }

        int     get_max_win_width();
        void    correct_items_positions();
        void    msw_rescale();
        void    reset_height();
        void    update_visibility(LineShow line_show);

        void render_separator(wxDC& dc, wxCoord v_pos);

        void    render(wxDC& dc, wxCoord h_pos, wxCoord v_pos);
        wxCoord draw_text      (wxDC& dc, wxPoint pos, const wxString& text, const wxColour* color, int width, bool is_url = false, bool is_main = false);
        wxPoint draw_blinking_bmp(wxDC& dc, wxPoint pos, bool is_blinking);
        wxPoint draw_act_bmps(wxDC& dc, wxPoint pos, const wxBitmap& bmp_undo_to_sys, const wxBitmap& bmp_undo, bool is_blinking, size_t rect_id = 0);
        wxCoord draw_edit_bmp(wxDC& dc, wxPoint pos, const wxBitmap& bmp_edit);
        // The settings view's chip after the label: "Not in Bambu Studio" or "Hidden" (a letter when the label column is full).
        bool    has_chip() const { return show == LineShow::ShownNotInBambu || shown_although_hidden(show); }
        wxString chip_tooltip() const;
        void    draw_chip(wxDC& dc, wxCoord v_pos, wxCoord column_end);
        bool    launch_browser() const;
        bool    is_separator() const { return og_line.is_separator(); }

        std::vector<wxRect> rects_undo_icon;
        std::vector<wxRect> rects_undo_to_sys_icon;
        std::vector<wxRect> rects_edit_icon;
        wxRect              rect_label;
        wxRect              rect_chip;
    };

    std::vector<CtrlLine> ctrl_lines;

    bool    update_label_width();
    // Of the line's text alone.
    int     label_height(const Line& line);
    // Of one of the rows of a line with several options.
    int     row_height(const Line& line, int height) const;

public:
    OG_CustomCtrl(  wxWindow* parent,
                    OptionsGroup* og,
                    const wxPoint& pos = wxDefaultPosition,
                    const wxSize& size = wxDefaultSize,
                    const wxValidator& val = wxDefaultValidator,
                    const wxString& name = wxEmptyString);
    ~OG_CustomCtrl() {}

    void    OnPaint(wxPaintEvent&);
    void    OnMotion(wxMouseEvent& event);
    void    OnLeftDown(wxMouseEvent& event);
    void    OnRightUp(wxMouseEvent& event);
    void    OnLeaveWin(wxMouseEvent& event);

    void    init_ctrl_lines();
    bool    update_visibility(ConfigOptionMode mode) { return update_visibility(view_filter_for_level(mode)); }
    bool    update_visibility(const ViewFilter& filter);
    void    correct_window_position(wxWindow* win, const Line& line, Field* field = nullptr);
    void    correct_widgets_position(wxSizer* widget, const Line& line, Field* field = nullptr);
    void    init_max_win_width();
    void    set_max_win_width(int max_win_width);
    int     get_max_win_width() { return m_max_win_width; }

    //BBS
    int    get_title_width();
    // BBS
    void fixup_items_positions();
    // Edge: a control in a line changed its height: the lines take their height again, smaller or larger, and the group
    // its size.
    void    refit_lines(bool layout = true);
    // The sidebar: the label column follows the width of the page; the caller lays out.
    void    fit_width();
    // What a row of the sidebar needs beside its label, with the page's borders and scroll bar.
    static int width_beside_label(wxWindow* window);

    void    msw_rescale();
    void    sys_color_changed();

    wxPoint get_pos(const Line& line, Field* field = nullptr);
    int     get_height(const Line& line);

    // The undo icons on the rows shown, where the next paint puts them.
    std::vector<AgentRegion> agent_regions() const override;

    OptionsGroup*  opt_group;

};

}}

#endif /* slic3r_OG_CustomCtrl_hpp_ */
