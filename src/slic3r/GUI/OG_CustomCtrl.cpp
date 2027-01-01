#include "OG_CustomCtrl.hpp"
#include "OptionsGroup.hpp"
#include "MarkdownTip.hpp"
#include "Plater.hpp"
#include "GUI_App.hpp"
#include "MsgDialog.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/SidebarLayout.hpp"

#include <wx/bitmap.h>
#include <wx/dcmemory.h>
#include <wx/utils.h>
#include <boost/algorithm/string/split.hpp>
#include "libslic3r/Utils.hpp"
#include "I18N.hpp"
#include "format.hpp"
#include <slic3r/GUI/Widgets/Button.hpp>
#include <slic3r/GUI/Widgets/Label.hpp>

namespace Slic3r { namespace GUI {

 // BBS: modify param ui style
    constexpr int titleWidth = 20;
    constexpr int ctrlWidth = 50;

#define DISABLE_BLINKING
#define DISABLE_UNDO_SYS

static bool is_point_in_rect(const wxPoint& pt, const wxRect& rect)
{
    return  rect.GetLeft() <= pt.x && pt.x <= rect.GetRight() &&
            rect.GetTop() <= pt.y && pt.y <= rect.GetBottom();
}

static wxSize get_bitmap_size(const wxBitmap& bmp)
{
#ifdef __APPLE__
    return bmp.GetScaledSize();
#else
    return bmp.GetSize();
#endif
}

OG_CustomCtrl::OG_CustomCtrl(   wxWindow*            parent,
                                OptionsGroup*        og,
                                const wxPoint&       pos /* = wxDefaultPosition*/,
                                const wxSize&        size/* = wxDefaultSize*/,
                                const wxValidator&   val /* = wxDefaultValidator*/,
                                const wxString&      name/* = wxEmptyString*/) :
    wxPanel(parent, wxID_ANY, pos, size, /*wxWANTS_CHARS |*/ wxBORDER_NONE | wxTAB_TRAVERSAL),
    opt_group(og)
{
    if (!wxOSX)
        SetDoubleBuffered(true);// SetDoubleBuffered exists on Win and Linux/GTK, but is missing on OSX
    SetBackgroundColour(parent->GetBackgroundColour());

    // BBS: new font
    m_font = Label::Body_14;
    SetFont(m_font);
    m_em_unit = em_unit(m_parent);
    m_v_gap   = lround((opt_group->split_multi_line ? 1.0 : 1.2) * m_em_unit); // split_multi_line: the sidebar
    m_v_gap2  = lround(0.8 * m_em_unit);
    m_h_gap   = lround(0.2 * m_em_unit);

    //m_bmp_mode_sz       = get_bitmap_size(create_scaled_bitmap("mode_simple", this, wxOSX ? 10 : 12));
    m_bmp_blinking_sz   = get_bitmap_size(create_scaled_bitmap("blank_16", this));

    init_ctrl_lines();// from og.lines()

    this->Bind(wxEVT_PAINT,     &OG_CustomCtrl::OnPaint, this);
    this->Bind(wxEVT_MOTION,    &OG_CustomCtrl::OnMotion, this);
    this->Bind(wxEVT_LEFT_DOWN, &OG_CustomCtrl::OnLeftDown, this);
    this->Bind(wxEVT_RIGHT_UP,  &OG_CustomCtrl::OnRightUp, this);
    this->Bind(wxEVT_LEAVE_WINDOW, &OG_CustomCtrl::OnLeaveWin, this);
}

int OG_CustomCtrl::width_beside_label(wxWindow* window)
{
    const int em  = em_unit(window);
    const int gap = lround(0.2 * em);
    // The indent, the undo icon and the field; then the group's borders.
    return 2 * em + 4 + gap + get_bitmap_size(create_scaled_bitmap("blank_16", window)).GetWidth() + gap + Field::def_width_wider() * em + gap +
           em / 2 + 2 * 5 + std::max(0, wxSystemSettings::GetMetric(wxSYS_VSCROLL_X, window));
}

bool OG_CustomCtrl::update_label_width()
{
    const int full   = int(opt_group->label_width) * m_em_unit;
    int       width  = full;
    bool      narrow = false;
    if (const int room = opt_group->parent()->GetSize().x; opt_group->split_multi_line && room > 15 * m_em_unit) { // else not laid out yet
        const int rest = width_beside_label(opt_group->parent());
        int       text = 0; // right of the fields
        for (const Line& line : opt_group->get_lines())
            if (line.get_options().size() > 1)
                for (const Option& option : line.get_options())
                    if (!option.opt.label.empty())
                        text = std::max(text, GetTextExtent(_(option.opt.label)).x + 8);
        width  = SidebarLayout::label_width(room, rest, full, 8 * m_em_unit);
        narrow = room < std::min(full + rest + text, (SidebarLayout::COLUMN_EM - 1) * m_em_unit);
    }
    if (width == m_label_width && narrow == m_narrow)
        return false;
    m_label_width = width;
    m_narrow      = narrow;
    return true;
}

void OG_CustomCtrl::fit_width()
{
    if (!update_label_width())
        return;
    refit_lines(false);
    Refresh();
}

int OG_CustomCtrl::row_height(const Line& line, int height) const
{
    const int options = int(line.get_options().size());
    return (height - m_v_gap + m_v_gap2) / (options + (m_narrow && options > 1 ? 1 : 0));
}

int OG_CustomCtrl::label_height(const Line& line)
{
    const auto wrapped = [this](const wxString& text) {
        wxClientDC dc(this);
        dc.SetFont(m_font);
        wxString lines;
        return Label::split_lines(dc, m_label_width, text, lines).y;
    };
    const std::vector<Option>& options  = line.get_options();
    const wxSize               label_sz = GetTextExtent(line.label);
    if (opt_group->split_multi_line && options.size() > 1) { // BBS
        int row  = label_sz.y;
        int rows = int(options.size());
        if (m_narrow) {
            ++rows;
            for (const Option& option : options)
                if (!option.opt.label.empty())
                    row = std::max(row, wrapped(_(option.opt.label)));
        }
        return (row + m_v_gap2) * rows + m_v_gap - m_v_gap2;
    }
    if (m_narrow && !line.label.IsEmpty())
        return wrapped(line.label) + m_v_gap;
    return label_sz.y * (label_sz.GetWidth() > m_label_width ? 2 : 1) + m_v_gap;
}

void OG_CustomCtrl::init_ctrl_lines()
{
    update_label_width();
    const std::vector<Line>& og_lines = opt_group->get_lines();
    for (const Line& line : og_lines)
    {
        if (line.is_separator()) {
            ctrl_lines.emplace_back(CtrlLine(0, this, line));
            continue;
        }

        if (line.full_width && (
            // description line
            line.widget != nullptr ||
            // description line with widget (button)
            !line.get_extra_widgets().empty())
            )
            continue;

        const std::vector<Option>& option_set = line.get_options();
        wxCoord height;

        // if we have a single option with no label, no sidetext just add it directly to sizer
        if (option_set.size() == 1 && opt_group->label_width == 0 && option_set.front().opt.full_width &&
            option_set.front().opt.sidetext.size() == 0 && option_set.front().side_widget == nullptr &&
            line.get_extra_widgets().size() == 0)
        {
            height = m_bmp_blinking_sz.GetHeight() + m_v_gap;
            ctrl_lines.emplace_back(CtrlLine(height, this, line, true));
        }
        else if (opt_group->label_width != 0 && (!line.label.IsEmpty() || line_is_legend(line)) )
        {
            height = label_height(line);
            ctrl_lines.emplace_back(CtrlLine(height, this, line, false, opt_group->staticbox));
        }
        else
            assert(false);
    }
}

int OG_CustomCtrl::get_height(const Line& line)
{
    for (auto ctrl_line : ctrl_lines)
        if (&ctrl_line.og_line == &line)
            return ctrl_line.height;
        
    return 0;
}

wxPoint OG_CustomCtrl::get_pos(const Line& line, Field* field_in/* = nullptr*/)
{
    // BBS: new layout
    wxCoord v_pos = 0;
    wxCoord h_pos = get_title_width() * m_em_unit;

    auto correct_line_height = [](int& line_height, wxWindow* win)
    {
        int win_height = win->GetSize().GetHeight();
        if (line_height < win_height)
            line_height = win_height;
    };

    auto correct_horiz_pos = [this](int& h_pos, Field* field) {
        if (m_max_win_width > 0 && field->getWindow()) {
            int win_width = field->getWindow()->GetSize().GetWidth();
            if (dynamic_cast<CheckBox*>(field))
                win_width *= 0.5;
            h_pos += m_max_win_width - win_width;
        }
    };

    auto add_label_width = [&h_pos, this](CtrlLine &ctrl_line, wxString const & label, int label_width) {
        wxClientDC dc(this);
        dc.SetFont(m_font);
        wxString multiline_text;
        auto size = Label::split_lines(dc, label_width, label, multiline_text);
        if (label_width > 0) size.x = label_width;
        h_pos += size.x + m_h_gap;
        if (ctrl_line.height < size.y)
            ctrl_line.height = size.y;
    };

    auto add_buttons_width = [&h_pos, this] (int blinking_button_width) {
#ifndef DISABLE_BLINKING
#  ifndef DISABLE_UNDO_SYS
        h_pos += 3 * blinking_button_width;
#  else
        h_pos += 2 * blinking_button_width;
#  endif
#else
#  ifndef DISABLE_UNDO_SYS
        h_pos += 2 * blinking_button_width;
#  else
        h_pos += 1 * blinking_button_width;
#  endif
#endif
    };

    for (CtrlLine& ctrl_line : ctrl_lines) {
        if (&ctrl_line.og_line == &line)
        {
            // BBS: new layout
            // h_pos = m_bmp_mode_sz.GetWidth() + m_h_gap;
            if (line.near_label_widget_win) {
                wxSize near_label_widget_sz = line.near_label_widget_win->GetSize();
                if (field_in)
                    h_pos += near_label_widget_sz.GetWidth() + m_h_gap;
                else
                    break;
            }

            wxString label = line.label;
            if (m_narrow && line.get_options().size() > 1) {
                label.clear();
                v_pos += row_height(line, ctrl_line.height);
            }
            if (opt_group->label_width != 0)
                add_label_width(ctrl_line, label, m_label_width);

            int blinking_button_width = m_bmp_blinking_sz.GetWidth() + m_h_gap;

            if (line.widget) {
                // Widget rows with undo UI (serialized list as one value) reserve the same revert-button
                // slot as option rows when option_label_at_right. Other widget rows keep the blink slot.
                if (line.has_undo_ui() && opt_group->option_label_at_right)
                    add_buttons_width(blinking_button_width);
#ifndef DISABLE_BLINKING
                else if (!line.has_undo_ui())
                    h_pos += blinking_button_width;
#endif
                // A widget-only row (no option) in a group whose option rows keep the revert-button slot in front of
                // their control (option_label_at_right: every Process tab page, see below) starts its widget in the
                // same column as those controls. Without this the Prime tower group's "Use Bambu defaults" button sat
                // one slot left of the Enable checkbox and the Width field (owner hand test of #1080). Lines that
                // carry an option next to their widget keep their old position.
                if (opt_group->option_label_at_right && line.get_options().empty() && !line.has_undo_ui())
                    add_buttons_width(blinking_button_width);

                for (auto child : line.widget_sizer->GetChildren())
                    if (child->IsWindow())
                        correct_line_height(ctrl_line.height, child->GetWindow());
                break;
            }

            if (opt_group->option_label_at_right) // BBS: position buttons at right
                add_buttons_width(blinking_button_width);

            // If we have a single option with no sidetext
            const std::vector<Option>& option_set = line.get_options();
            if (option_set.size() == 1 && option_set.front().opt.sidetext.size() == 0 &&
                option_set.front().side_widget == nullptr && line.get_extra_widgets().size() == 0)
            {
                // BBS: new layout
                // h_pos += 3 * blinking_button_width;
                Field* field = opt_group->get_field(option_set.front().opt_id);
                correct_line_height(ctrl_line.height, field->getWindow());
                correct_horiz_pos(h_pos, field);
                break;
            }

            bool is_multioption_line = option_set.size() > 1;
            for (auto opt : option_set) {
                Field* field = opt_group->get_field(opt.opt_id);
                correct_line_height(ctrl_line.height, field->getWindow());

                if (!opt_group->option_label_at_right) { // BBS: position option label at right
                    ConfigOptionDef option = opt.opt;
                    // add label if any
                    if (is_multioption_line && !option.label.empty()) {
                        //!            To correct translation by context have to use wxGETTEXT_IN_CONTEXT macro from wxWidget 3.1.1
                        auto label = (option.label == L_CONTEXT("Top", "Layers") || option.label == L_CONTEXT("Bottom", "Layers")) ? _CTX(option.label, "Layers") :
                                                                                                                                     _(option.label);
                        // BBS
                        // label += ":";
                        add_label_width(ctrl_line, label, opt_group->sublabel_width * m_em_unit);
                        h_pos += 8;
                    }

                }

                if (field == field_in) {
                    correct_horiz_pos(h_pos, field);
                    break;
                }
                if (opt_group->split_multi_line) {// BBS
                    v_pos += row_height(line, ctrl_line.height);
                } else {
                    // BBS: new layout
                    h_pos += field->getWindow()->GetSize().x;
                    add_buttons_width(blinking_button_width);
                    if (option_set.size() == 1 && option_set.front().opt.full_width)
                        break;

                    // add sidetext if any
                    if (!field->combine_side_text() && (!opt.opt.sidetext.empty() || opt_group->sidetext_width > 0))
                        h_pos += opt_group->sidetext_width * m_em_unit + m_h_gap;

                    if (opt.opt_id != option_set.back().opt_id) //! istead of (opt != option_set.back())
                        h_pos += lround(0.6 * m_em_unit);
                }
            }
            break;
        }
        if (ctrl_line.is_visible)
            v_pos += ctrl_line.height;
    }

    return wxPoint(h_pos, v_pos);
}

// BBS: draw multi-line title
static void draw_title(wxDC& dc, wxPoint pos, const wxString& text, const wxColour* color, int width)
{
    wxString multiline_text;
    if (width > 0 && dc.GetTextExtent(text).x > width) {
        multiline_text = text;

        size_t idx = size_t(-1);
        size_t start = 0;
        for (size_t i = 0; i < multiline_text.Len(); i++)
        {
            if (multiline_text[i] == ' ')
            {
                if (dc.GetTextExtent(multiline_text.SubString(start, i)).x < width)
                    idx = i;
                else {
                    if (idx == size_t(-1))
                        idx = i;
                    multiline_text[idx] = '\n';
                    start = idx + 1;
                    idx = size_t(-1);
                }
            }
        }
        if (idx != size_t(-1))
            multiline_text[idx] = '\n';
    }

    if (!text.IsEmpty()) {
        const wxString& out_text = multiline_text.IsEmpty() ? text : multiline_text;
        wxCoord text_width, text_height;
        dc.GetMultiLineTextExtent(out_text, &text_width, &text_height);

        wxColour old_clr = dc.GetTextForeground();
        wxFont old_font = dc.GetFont();
        dc.SetTextForeground(color ? *color :
#ifdef _WIN32
            wxGetApp().get_label_clr_default());
#else
            wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT));
#endif /* _WIN32 */
        dc.DrawText(out_text, pos);
        dc.SetTextForeground(old_clr);
        dc.SetFont(old_font);

        if (width < 1)
            width = text_width;
    }
}

void OG_CustomCtrl::OnPaint(wxPaintEvent&)
{
    // case, when custom controll is destroyed but doesn't deleted from the evet loop
    if(!this->opt_group->custom_ctrl)
        return;

    wxPaintDC dc(this);

    wxCoord h_pos = get_title_width() * m_em_unit + 4; // ORCA Align label with group title. StaticLine.cpp uses 18px for icon 5px for spacing. Spacing doesnt scales on messureSize()
    wxCoord v_pos = 0;
    // BBS: new layout
    if (!GetLabel().IsEmpty()) {
        dc.SetFont(Label::Head_16);
        wxColour color = StateColor::darkModeColorFor("#283436");
        draw_title(dc, {0, v_pos}, GetLabel(), &color, h_pos);
        dc.SetFont(m_font);
    }
    for (CtrlLine& line : ctrl_lines) {
        if (!line.is_visible)
            continue;
        line.render(dc, h_pos, v_pos);
        v_pos += line.height;
    }
}

std::string revert_icon_state(const std::string& bitmap_name)
{
    // Tab: m_bmp_value_revert and m_bmp_value_unlock. "dot" and "unlock_normal" are empty pictures.
    if (bitmap_name == "undo")
        return "changed";
    if (bitmap_name == "lock_normal")
        return "own value";
    return {};
}

std::string agent_option_key(const std::string& opt_id)
{
    const size_t tag = opt_id.find('#');
    return tag == std::string::npos ? opt_id : opt_id.substr(0, tag) + "[" + opt_id.substr(tag + 1) + "]";
}

std::vector<AgentRegion> OG_CustomCtrl::agent_regions() const
{
    std::vector<AgentRegion> regions;
    if (opt_group == nullptr || !opt_group->custom_ctrl)
        return regions;

    // Laid out as OnPaint() does, on copies of the lines: a row that appeared or moved since the last paint has the
    // places of an earlier one, and reading must not change those.
    wxBitmap   bitmap(1, 1);
    wxMemoryDC dc(bitmap);
    dc.SetFont(m_font);
    const wxCoord h_pos = const_cast<OG_CustomCtrl*>(this)->get_title_width() * m_em_unit + 4;
    wxCoord       v_pos = 0;
    const bool    menu  = opt_group->m_has_view_menu && opt_group->m_has_view_menu();
    for (const CtrlLine& line : ctrl_lines) {
        if (!line.is_visible)
            continue;
        const wxCoord top = v_pos;
        v_pos += line.height;
        const std::vector<Option>& options = line.og_line.get_options();
        const bool                 to_sys  = line.og_line.undo_to_sys;

        // Custom settings view: the row takes a right-click.
        if (menu && !line.is_separator()) {
            AgentRegion row;
            row.kind  = "setting_row";
            row.label = line.og_line.label;
            if (row.label.IsEmpty())
                row.label = from_u8(line_view_key(line.og_line));
            row.value        = shown_although_hidden(line.show)               ? wxString("hidden, shown anyway") :
                               line.show == LineShow::ShownNotInBambu ? wxString("not in Bambu Studio") :
                                                                                wxString();
            row.rect         = wxRect(0, top, std::max(1, int(h_pos)), line.height);
            row.at           = wxPoint(row.rect.width / 2, top + line.height / 2);
            row.left         = false;
            row.left_instead = "use the row's own controls";
            regions.push_back(std::move(row));
        }

        // The state of each icon first: most rows have none to show.
        std::vector<std::string> states(options.size());
        bool                     any = false;
        for (size_t i = 0; i < options.size(); ++i) {
            const ScalableBitmap* bmp = nullptr;
            if (line.og_line.has_undo_ui())
                bmp = to_sys ? line.og_line.undo_to_sys_bitmap() : line.og_line.undo_bitmap();
            else if (Field* field = opt_group->get_field(options[i].opt_id))
                bmp = to_sys ? field->undo_to_sys_bitmap() : field->undo_bitmap();
            if (bmp != nullptr)
                states[i] = revert_icon_state(bmp->name());
            any = any || !states[i].empty();
        }
        if (!any)
            continue;

        CtrlLine laid_out = line;
        laid_out.rects_undo_icon.assign(options.size(), wxRect());
        laid_out.rects_undo_to_sys_icon.assign(options.size(), wxRect());
        laid_out.rects_edit_icon.clear();
        laid_out.render(dc, h_pos, top);
        for (size_t i = 0; i < options.size(); ++i) {
            const wxRect& rect = to_sys ? laid_out.rects_undo_to_sys_icon[i] : laid_out.rects_undo_icon[i];
            if (states[i].empty() || rect.IsEmpty())
                continue;
            AgentRegion region;
            region.kind   = "revert";
            region.option = agent_option_key(options[i].opt_id);
            region.label  = line.og_line.label;
            if ((options.size() > 1 || region.label.IsEmpty()) && !options[i].opt.label.empty())
                region.label += (region.label.IsEmpty() ? "" : ": ") + _(options[i].opt.label);
            region.value   = from_u8(states[i]);
            region.rect    = rect;
            region.at      = wxPoint(rect.x + rect.width / 2, rect.y + rect.height / 2);
            region.repaint = true;
            regions.push_back(std::move(region));
        }
    }
    return regions;
}

void OG_CustomCtrl::OnMotion(wxMouseEvent& event)
{
    const wxPoint pos = event.GetLogicalPosition(wxClientDC(this));
    wxString tooltip;
    std::string markdowntip;

    // BBS: markdown tip
    CtrlLine* focusedLine = nullptr;
    // BBS

    bool suppress_hyperlinks = false;

    wxCoord next_top = 0; // as OnPaint() stacks the lines
    for (CtrlLine& line : ctrl_lines) {
        if (!line.is_visible) continue;
        const wxCoord top = next_top;
        next_top += line.height;
        if (line.has_chip() && is_point_in_rect(pos, line.rect_chip)) {
            tooltip = line.chip_tooltip();
            line.is_focused = false;
            break;
        }
        line.is_focused = is_point_in_rect(pos, line.rect_label);
        if (line.is_focused) {
            if (!suppress_hyperlinks && !line.og_line.label_path.empty())
                tooltip = OptionsGroup::get_url(line.og_line.label_path) + "\n\n";
            if (!line.og_line.grey_note.IsEmpty())
                tooltip += line.og_line.grey_note + "\n\n";
            tooltip += line.og_line.label_tooltip;
            // BBS: markdown tip
            focusedLine = &line;
            const t_config_option_key* first_opt_id = line_first_option_id(line.og_line);
            markdowntip = line.og_line.label.empty()
                ? (first_opt_id ? *first_opt_id : std::string()) : into_u8(line.og_line.label);
            markdowntip.erase(0, markdowntip.find_last_of('#') + 1);
            // BBS
            break;
        }

        size_t undo_icons_cnt = line.rects_undo_icon.size();
        assert(line.rects_undo_icon.size() == line.rects_undo_to_sys_icon.size());
        const std::vector<Option>& option_set = line.og_line.get_options();
        for (size_t opt_idx = 0; opt_idx < undo_icons_cnt; opt_idx++) {
            const std::string& opt_key = option_set[opt_idx].opt_id;
            if (is_point_in_rect(pos, line.rects_undo_icon[opt_idx])) {
                if (line.og_line.has_undo_ui())
                    tooltip = *line.og_line.undo_tooltip();
                else if (Field* field = opt_group->get_field(opt_key))
                    tooltip = *field->undo_tooltip();
                break;
            }
            if (is_point_in_rect(pos, line.rects_undo_to_sys_icon[opt_idx])) {
                if (line.og_line.has_undo_ui())
                    tooltip = *line.og_line.undo_to_sys_tooltip();
                else if (Field* field = opt_group->get_field(opt_key))
                    tooltip = *field->undo_to_sys_tooltip();
                break;
            }
            if (opt_idx < line.rects_edit_icon.size() && is_point_in_rect(pos, line.rects_edit_icon[opt_idx])) {
                if (Field* field = opt_group->get_field(opt_key); field && field->has_edit_ui())
                    tooltip = *field->edit_tooltip();
                break;
            }
        }
        // A greyed field shows no tooltip of its own: the mouse over it lands here.
        if (tooltip.IsEmpty() && !line.og_line.grey_note.IsEmpty() && pos.y >= top && pos.y < next_top)
            tooltip = line.og_line.grey_note;
        if (!tooltip.IsEmpty())
            break;
    }

    // Set tooltips with information for each icon
    // BBS: markdown tip
    if (!markdowntip.empty()) {
        wxWindow* window = GetGrandParent();
        assert(focusedLine);
        wxPoint pos2 = { 250, focusedLine->rect_label.y };
        pos2 = ClientToScreen(pos2);
        if (MarkdownTip::ShowTip(markdowntip, into_u8(tooltip), pos2)) {
            tooltip.clear();
        }
    }
    else {
        MarkdownTip::ShowTip(markdowntip, "", {tooltip.empty() ? 0 : 1, 0});
    }
    if (GetToolTipText() != tooltip)
        this->SetToolTip(tooltip);
    // BBS

    Refresh();
    Update();
    event.Skip();
}

void OG_CustomCtrl::OnLeftDown(wxMouseEvent& event)
{
    const wxPoint pos = event.GetLogicalPosition(wxClientDC(this));

    for (const CtrlLine& line : ctrl_lines) {
        if (!line.is_visible) continue;
        if (line.launch_browser())
            return;
        size_t undo_icons_cnt = line.rects_undo_icon.size();
        assert(line.rects_undo_icon.size() == line.rects_undo_to_sys_icon.size());

        const std::vector<Option>& option_set = line.og_line.get_options();
        for (size_t opt_idx = 0; opt_idx < undo_icons_cnt; opt_idx++) {
            const std::string& opt_key = option_set[opt_idx].opt_id;
            if (is_point_in_rect(pos, line.rects_undo_icon[opt_idx])) {
                if (line.og_line.has_undo_ui()) {
                    if (ConfigOptionsGroup* conf_OG = dynamic_cast<ConfigOptionsGroup*>(line.ctrl->opt_group))
                        conf_OG->back_to_initial_value(opt_key);
                }
                else if (Field* field = opt_group->get_field(opt_key))
                    field->on_back_to_initial_value();
                event.Skip();
                return;
            }
            if (is_point_in_rect(pos, line.rects_undo_to_sys_icon[opt_idx])) {
                if (line.og_line.has_undo_ui()) {
                    if (ConfigOptionsGroup* conf_OG = dynamic_cast<ConfigOptionsGroup*>(line.ctrl->opt_group))
                        conf_OG->back_to_sys_value(opt_key);
                }
                else if (Field* field = opt_group->get_field(opt_key))
                    field->on_back_to_sys_value();
                event.Skip();
                return;
            }

            if (opt_idx < line.rects_edit_icon.size() && is_point_in_rect(pos, line.rects_edit_icon[opt_idx])) {
                if (Field* field = opt_group->get_field(opt_key))
                    field->on_edit_value();
                event.Skip();
                return;
            }
        }
    }

    SetFocusIgnoringChildren();
}

// The settings view's menu for the row under the pointer (Custom view: "Hide this setting" ...).
void OG_CustomCtrl::OnRightUp(wxMouseEvent& event)
{
    const wxPoint pos  = event.GetLogicalPosition(wxClientDC(this));
    const Line*   row  = nullptr;
    wxCoord       next = 0; // as OnPaint() stacks the lines
    for (const CtrlLine& line : ctrl_lines) {
        if (!line.is_visible)
            continue;
        next += line.height;
        if (pos.y < next) {
            if (!line.is_separator())
                row = &line.og_line;
            break;
        }
    }
    // The entry picked may have rebuilt the page: nothing of this control is used after it.
    if (!opt_group->m_on_view_menu || !opt_group->m_on_view_menu(row, this))
        event.Skip();
}

void OG_CustomCtrl::OnLeaveWin(wxMouseEvent& event)
{
    for (CtrlLine& line : ctrl_lines)
        line.is_focused = false;

    // BBS: markdown tip
    MarkdownTip::ShowTip("", "", {});

    Refresh();
    Update();
    event.Skip();
}

bool OG_CustomCtrl::update_visibility(const ViewFilter& filter)
{
    if (update_label_width())
        for (CtrlLine& line : ctrl_lines)
            line.reset_height();
    // BBS: new layout
    wxCoord    h_pos = (ctrlWidth + get_title_width() - titleWidth) * m_em_unit;
    wxCoord    h_pos2 = get_title_width() * m_em_unit;
    wxCoord    v_pos = 0;

    // Settings views (SettingsView line_show): in Basic / Advanced / Developer every line is today's
    // `line_mode <= level`, a widget-only row (no option) counting as Simple. In the Bambu view a
    // widget-only row follows its group: shown while the group shows at least one option line.
    bool has_visible_option_line = false;
    bool has_line_hidden_by_user = false; // Custom view
    if (filter.keyed())
        for (const CtrlLine& line : ctrl_lines)
            if (!line.is_separator() && !line.og_line.get_options().empty() && line.og_line.toggle_visible) {
                const std::vector<std::string> ids  = line_option_ids(line.og_line);
                const std::string              row  = line_view_key(line.og_line);
                const ConfigOptionMode         mode = line_mode(line.og_line);
                if (Slic3r::shown(line_show(filter, ids, mode, row)))
                    has_visible_option_line = true;
                else if (line_hidden_by_user(filter, ids, mode, row))
                    has_line_hidden_by_user = true;
            }

    bool has_visible_lines = false;
    for (CtrlLine& line : ctrl_lines) {
        line.update_visibility(line.og_line.get_options().empty() ?
                                   widget_line_show(filter, has_visible_option_line, line_mode(line.og_line), has_line_hidden_by_user) :
                                   line_show(filter, line_option_ids(line.og_line), line_mode(line.og_line), line_view_key(line.og_line)));
        if (line.is_visible) {
            v_pos += (wxCoord)line.height;

            if (!line.is_separator()) { // Ignore separators
                has_visible_lines = true;
            }
        }
    }
    // BBS: multi-line title
    SetFont(Label::Head_16);
    wxSize label_sz = GetTextExtent(GetLabel());
    SetFont(m_font);
    auto lineHeight = label_sz.y;
    while (label_sz.x > h_pos2) {
        label_sz.x -= h_pos2;
        label_sz.y += lineHeight;
    }
    if (v_pos < label_sz.y) v_pos = label_sz.y;

    this->SetMinSize(wxSize(opt_group->split_multi_line ? 1 : h_pos, v_pos));

    return has_visible_lines;
}

void OG_CustomCtrl::refit_lines(bool layout)
{
    wxCoord v_pos = 0;
    for (CtrlLine& line : ctrl_lines) {
        line.reset_height();
        line.correct_items_positions();
        if (line.is_visible)
            v_pos += line.height;
    }
    const wxSize size(GetMinSize().x, v_pos);
    if (GetMinSize() == size)
        return;
    SetMinSize(size);
    if (layout)
        GetParent()->Layout();
    Refresh();
}

// BBS: call by Tab/Page
void OG_CustomCtrl::fixup_items_positions()
{
    if (GetParent() == nullptr || GetPosition().y + GetSize().y < GetParent()->GetSize().y)
        return;
    for (CtrlLine& line : ctrl_lines) {
        line.correct_items_positions();
    }
}

void OG_CustomCtrl::correct_window_position(wxWindow* win, const Line& line, Field* field/* = nullptr*/)
{
    wxPoint pos = get_pos(line, field);
    int line_height = get_height(line);
    if (opt_group->split_multi_line) { // BBS
        if (line.get_options().size() > 1)
            line_height = row_height(line, line_height);
    }
    pos.y += std::max(0, int(0.5 * (line_height - win->GetSize().y)));
    win->SetPosition(pos);
};

void OG_CustomCtrl::correct_widgets_position(wxSizer* widget, const Line& line, Field* field/* = nullptr*/) {
    auto children = widget->GetChildren();
    wxPoint line_pos = get_pos(line, field);
    int line_height = get_height(line);
    for (auto child : children)
        if (child->IsWindow()) {
            wxPoint pos = line_pos;
            wxSize  sz = child->GetWindow()->GetSize();
            // Edge: a button in the place of a field is as wide as the sidebar leaves it, up to its text.
            if (auto* button = dynamic_cast<Button*>(child->GetWindow()); button != nullptr && opt_group->split_multi_line && field == nullptr &&
                                                                          line.widget_sizer == widget && line.get_options().empty()) {
                const int full = button->GetMinSize().x;
                const int room = opt_group->parent()->GetSize().x - width_beside_label(opt_group->parent()) - m_label_width;
                sz.x = m_narrow ? std::min(full, int(Field::def_width_wider() * m_em_unit) + std::max(0, room)) : full;
                button->SetSize(sz);
            }
            pos.y += std::max(0, int(0.5 * (line_height - sz.y)));
            if (line.extra_widget_sizer && widget == line.extra_widget_sizer)
                pos.x += m_h_gap;
            child->GetWindow()->SetPosition(pos);
            line_pos.x += sz.x + m_h_gap;
        }
};

void OG_CustomCtrl::init_max_win_width()
{
    if (opt_group->ctrl_horiz_alignment == wxALIGN_RIGHT && m_max_win_width == 0)
        for (CtrlLine& line : ctrl_lines) {
            if (int max_win_width = line.get_max_win_width();
                m_max_win_width < max_win_width)
                m_max_win_width = max_win_width;
        }
}

int OG_CustomCtrl::get_title_width()
{
    if (!GetLabel().IsEmpty())
        return titleWidth;
    else
        return 2;
}

void OG_CustomCtrl::set_max_win_width(int max_win_width)
{
    if (m_max_win_width == max_win_width)
        return;
    m_max_win_width = max_win_width;
    for (CtrlLine& line : ctrl_lines)
        line.correct_items_positions();

    GetParent()->Layout();
}


void OG_CustomCtrl::msw_rescale()
{
#ifdef __WXOSX__
    return;
#endif
    // BBS: new font
    m_font = Label::Body_14;
    SetFont(m_font);
    m_em_unit   = em_unit(m_parent);
    m_v_gap     = lround((opt_group->split_multi_line ? 1.0 : 1.2) * m_em_unit);
    m_v_gap2    = lround(0.8 * m_em_unit);
    m_h_gap     = lround(0.2 * m_em_unit);

    //m_bmp_mode_sz = create_scaled_bitmap("mode_simple", this, wxOSX ? 10 : 12).GetSize();
    m_bmp_blinking_sz = create_scaled_bitmap("blank_16", this).GetSize();

    m_max_win_width = 0;
    update_label_width();

    wxCoord    h_pos = (ctrlWidth + get_title_width() - titleWidth) * m_em_unit;
    wxCoord    h_pos2 = get_title_width() * m_em_unit;
    wxCoord    v_pos = 0;
    for (CtrlLine& line : ctrl_lines) {
        line.msw_rescale();
        if (line.is_visible)
            v_pos += (wxCoord)line.height;
    }
    // BBS: multi-line title
    SetFont(Label::Head_16);
    wxSize label_sz = GetTextExtent(GetLabel());
    SetFont(m_font);
    auto lineHeight = label_sz.y;
    while (label_sz.x > h_pos2) {
        label_sz.x -= h_pos2;
        label_sz.y += lineHeight;
    }
    if (v_pos < label_sz.y) v_pos = label_sz.y;
    // BBS: new layout
    this->SetMinSize(wxSize(opt_group->split_multi_line ? 1 : h_pos, v_pos));

    GetParent()->Layout();
}

void OG_CustomCtrl::sys_color_changed()
{
}

OG_CustomCtrl::CtrlLine::CtrlLine(  wxCoord         height,
                                    OG_CustomCtrl*  ctrl,
                                    const Line&     og_line,
                                    bool            draw_just_act_buttons /* = false*/,
                                    bool            draw_mode_bitmap/* = true*/):
    height(height),
    ctrl(ctrl),
    og_line(og_line),
    draw_just_act_buttons(draw_just_act_buttons),
    draw_mode_bitmap(draw_mode_bitmap)
{

    for (size_t i = 0; i < og_line.get_options().size(); i++) {
        rects_undo_icon.emplace_back(wxRect());
        rects_undo_to_sys_icon.emplace_back(wxRect());
    }
}

int OG_CustomCtrl::CtrlLine::get_max_win_width()
{
    int max_win_width = 0;
    if (!draw_just_act_buttons) {
        const std::vector<Option>& option_set = og_line.get_options();
        for (auto opt : option_set) {
            Field* field = ctrl->opt_group->get_field(opt.opt_id);
            if (field && field->getWindow())
                max_win_width = field->getWindow()->GetSize().GetWidth();
        }
    }

    return max_win_width;
}

void OG_CustomCtrl::CtrlLine::correct_items_positions()
{
    if (draw_just_act_buttons || !is_visible)
        return;

    if (og_line.near_label_widget_win)
        ctrl->correct_window_position(og_line.near_label_widget_win, og_line);
    if (og_line.widget_sizer)
        ctrl->correct_widgets_position(og_line.widget_sizer, og_line);
    if (og_line.extra_widget_sizer)
        ctrl->correct_widgets_position(og_line.extra_widget_sizer, og_line);

    const std::vector<Option>& option_set = og_line.get_options();
    for (auto opt : option_set) {
        Field* field = ctrl->opt_group->get_field(opt.opt_id);
        if (!field)
            continue;
        if (field->getSizer())
            ctrl->correct_widgets_position(field->getSizer(), og_line, field);
        else if (field->getWindow())
            ctrl->correct_window_position(field->getWindow(), og_line, field);
    }
}

void OG_CustomCtrl::CtrlLine::msw_rescale()
{
    // if we have a single option with no label, no sidetext
    if (draw_just_act_buttons)
        height = get_bitmap_size(create_scaled_bitmap("empty")).GetHeight();

    reset_height();
    correct_items_positions();
}

// The height of the line's label alone; correct_items_positions() grows it to the line's controls.
void OG_CustomCtrl::CtrlLine::reset_height()
{
    if (ctrl->opt_group->label_width != 0 && !og_line.label.IsEmpty())
        height = ctrl->label_height(og_line);
}

void OG_CustomCtrl::CtrlLine::update_visibility(LineShow line_show)
{
    if (og_line.is_separator())
        return;
    const std::vector<Option>& option_set = og_line.get_options();

    // A widget-only row (no option, e.g. the Printer settings Extruder page's "Nozzles in this project" button and the rack
    // box) is shown in every mode (Bambu view: while its group shows an option line). front() of its empty option list read
    // null + 0x180 here (owner crash 2026-11-10, clicking Printer settings > Extruder 1 on any printer): line_mode() and
    // line_option_ids() handle the empty list.
    show       = line_show;
    is_visible = og_line.toggle_visible && Slic3r::shown(show);

    if (draw_just_act_buttons)
        return;

    if (og_line.near_label_widget_win)
        og_line.near_label_widget_win->Show(is_visible);
    if (og_line.widget_sizer)
        og_line.widget_sizer->ShowItems(is_visible);
    if (og_line.extra_widget_sizer)
        og_line.extra_widget_sizer->ShowItems(is_visible);

    for (auto opt : option_set) {
        Field* field = ctrl->opt_group->get_field(opt.opt_id);
        if (!field)
            continue;

        if (field->getSizer()) {
            auto children = field->getSizer()->GetChildren();
            for (auto child : children)
                if (child->IsWindow())
                    child->GetWindow()->Show(is_visible);
        }
        else if (field->getWindow())
            field->getWindow()->Show(is_visible);
    }

    correct_items_positions();
}

void OG_CustomCtrl::CtrlLine::render_separator(wxDC& dc, wxCoord v_pos)
{
    wxPoint begin(ctrl->m_h_gap, v_pos);
    wxPoint end(ctrl->GetSize().GetWidth() - ctrl->m_h_gap, v_pos);

    wxPen old_pen = dc.GetPen();
    // pen.SetColour(*wxLIGHT_GREY);
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.DrawLine(begin, end);
    dc.SetPen(old_pen);
}

void OG_CustomCtrl::CtrlLine::render(wxDC& dc, wxCoord h_pos, wxCoord v_pos)
{
    if (is_separator()) {
        render_separator(dc, v_pos);
        return;
    }

    // A widget-only row has no option and so no field.
    const t_config_option_key* first_opt_id = line_first_option_id(og_line);
    Field* field = first_opt_id ? ctrl->opt_group->get_field(*first_opt_id) : nullptr;

    bool suppress_hyperlinks = false;
    if (draw_just_act_buttons) {
        //BBS: GUI refactor
        wxCoord end = h_pos;
        if (field && field->undo_bitmap()) {
            // if (field)
            //  BBS: new layout
            const wxPoint pos = draw_act_bmps(dc, wxPoint(h_pos, v_pos), field->undo_to_sys_bitmap()->bmp(),
                                              field->undo_bitmap()->bmp(), field->blink());
            end = pos.x;
            if (field->has_edit_ui())
                end = draw_edit_bmp(dc, pos, *field->edit_bitmap());
        }
        // No label here (a G-code box): the chip stands after the icons.
        rect_chip = wxRect();
        if (has_chip()) {
            rect_label = wxRect(end, v_pos, 1, height);
            draw_chip(dc, v_pos, ctrl->GetSize().GetWidth());
            rect_label = wxRect();
        }
        return;
    }

    if (og_line.near_label_widget_win)
        h_pos += og_line.near_label_widget_win->GetSize().x + ctrl->m_h_gap;

    const std::vector<Option>& option_set = og_line.get_options();
    const bool    label_above = ctrl->m_narrow && option_set.size() > 1;
    const wxCoord label_pos   = h_pos;

    wxString label = og_line.label;
    wxColour blink_color = StateColor::darkModeColorFor("#009688");
    bool is_url_string = false;
    if (ctrl->opt_group->label_width != 0 && !label.IsEmpty()) {
        const wxColour* text_clr = field ? field->label_color() : og_line.label_color();
        // A widget row has no Field, the search highlights the Line itself.
        if (og_line.widget && og_line.blink())
            text_clr = &blink_color;
        for (const Option& opt : option_set) {
            Field* field = ctrl->opt_group->get_field(opt.opt_id);
            if (field && field->blink()) {
                text_clr = &blink_color;
                break;
            }
        }
        is_url_string = !suppress_hyperlinks && !og_line.label_path.empty();

        int flow_icon_offset = 0;
        {
            bool is_flow_variant_line = false;
            for (const Option& opt : option_set)
                if (is_filament_flow_variant_option(opt.opt_id)) { is_flow_variant_line = true; break; }
            if (is_flow_variant_line) {
                bool high_flow_supported = false;
                if (auto* cog = dynamic_cast<ConfigOptionsGroup*>(ctrl->opt_group))
                    if (const DynamicPrintConfig* cfg = cog->get_config())
                        if (auto* fs = cfg->option<ConfigOptionStrings>("filament_flow_support"))
                            high_flow_supported = fs->values.size() > 1;
                if (high_flow_supported) {
                    wxBitmap icon = create_scaled_bitmap("flow_variant", ctrl);
                    const wxSize isz = get_bitmap_size(icon);
                    dc.DrawBitmap(icon, h_pos, v_pos + lround((height - isz.GetHeight()) / 2.0));
                    flow_icon_offset = isz.GetWidth() + ctrl->m_h_gap;
                }
            }
        }
        // BBS
        const wxCoord line_height  = height;
        const int     label_column = label_above ? ctrl->GetSize().GetWidth() - h_pos - ctrl->m_h_gap : ctrl->m_label_width;
        if (label_above)
            height = ctrl->row_height(og_line, height);
        h_pos = draw_text(dc, wxPoint(h_pos + flow_icon_offset, v_pos), label /* + ":" */, text_clr, label_column - flow_icon_offset, is_url_string, true);
        rect_chip = wxRect();
        if (has_chip())
            draw_chip(dc, v_pos, h_pos - ctrl->m_h_gap);
        if (label_above) {
            v_pos += height;
            height = line_height;
            h_pos  = label_pos + ctrl->m_label_width + ctrl->m_h_gap;
        }
    }
    const wxRect rect_line_label = rect_label;

    // Widget rows have no Field; use the line's undo state and reserve the same
    // space as get_pos(), so the widget cannot cover the icon or its hit area.
    if (og_line.widget != nullptr) {
        if (og_line.has_undo_ui()) {
            if (!ctrl->opt_group->option_label_at_right)
                for (auto* child : og_line.widget_sizer->GetChildren())
                    if (child->IsWindow())
                        h_pos += child->GetWindow()->GetSize().x + ctrl->m_h_gap;
            draw_act_bmps(dc, wxPoint(h_pos, v_pos), og_line.undo_to_sys_bitmap()->bmp(),
                          og_line.undo_bitmap()->bmp(), og_line.blink());
        }
#ifndef DISABLE_BLINKING
        else
            draw_blinking_bmp(dc, wxPoint(h_pos, v_pos), og_line.blink());
#endif
        return;
    }

    // If we're here, we have more than one option or a single option with sidetext
    // so we need a horizontal sizer to arrange these things

    auto add_field_width = [&h_pos, this] (Field* field) {
        if (field) {
            if (field->getSizer())
            {
                auto children = field->getSizer()->GetChildren();
                for (auto child : children)
                    if (child->IsWindow())
                        h_pos += child->GetWindow()->GetSize().x + ctrl->m_h_gap;
            }
            else if (field->getWindow()) {
                h_pos += field->getWindow()->GetSize().x + ctrl->m_h_gap;
            }
        }
    };

    auto draw_buttons = [&h_pos, &dc, &v_pos, this](Field* field, size_t bmp_rect_id = 0) {
        if (field && field->undo_to_sys_bitmap()) {
            h_pos = draw_act_bmps(dc, wxPoint(h_pos, v_pos), field->undo_to_sys_bitmap()->bmp(), field->undo_bitmap()->bmp(), field->blink(), bmp_rect_id).x;
        }
#ifndef DISABLE_BLINKING
        else if (field && !field->undo_to_sys_bitmap() && field->blink()) 
            draw_blinking_bmp(dc, wxPoint(h_pos, v_pos), field->blink());
#endif
    };

    wxCoord h_pos2 = h_pos;
    // If we have a single option with no sidetext just add it directly to the grid sizer
    if (option_set.size() == 1 && option_set.front().opt.sidetext.size() == 0 &&
        option_set.front().side_widget == nullptr && og_line.get_extra_widgets().size() == 0)
    {
        // BBS: new layout
        if (ctrl->opt_group->option_label_at_right)
            draw_buttons(field);
        add_field_width(field);
        wxCoord h_pos3 = h_pos;
        if (!ctrl->opt_group->option_label_at_right)
            draw_buttons(field);
        // update width for full_width fields
        if (option_set.front().opt.full_width && field && field->getWindow())
            field->getWindow()->SetSize(std::max(ctrl->GetSize().x - h_pos2 + h_pos3 - h_pos - ctrl->m_em_unit * 3, 0), -1);
        return;
    }

    size_t bmp_rect_id = 0;
    bool is_multioption_line = option_set.size() > 1;
    for (const Option& opt : option_set) {
        field = ctrl->opt_group->get_field(opt.opt_id);
        ConfigOptionDef option = opt.opt;
        auto draw_option_label = [&](wxCoord x, int width) {
            //!            To correct translation by context have to use wxGETTEXT_IN_CONTEXT macro from wxWidget 3.1.1
            label = (option.label == L_CONTEXT("Top", "Layers") || option.label == L_CONTEXT("Bottom", "Layers")) ?
                    _CTX(option.label, "Layers") : _(option.label);
            //if (!ctrl->opt_group->option_label_at_right) // BBS
                //label += ":";

            if (is_url_string)
                is_url_string = false;
            else if(opt == option_set.front())
                is_url_string = !suppress_hyperlinks && !og_line.label_path.empty();
            wxColor c = StateColor::darkModeColorFor("#6B6B6B");
            return draw_text(dc, wxPoint(x, v_pos), label, field ? (field->blink() ? &blink_color : &c) : nullptr, width, is_url_string) + 8;
        };
        const bool has_label = is_multioption_line && !option.label.empty();
        if (has_label && label_above)
            draw_option_label(label_pos, ctrl->m_label_width);
        if (ctrl->opt_group->option_label_at_right)
            draw_buttons(field, bmp_rect_id++);
        if (ctrl->opt_group->option_label_at_right) // BBS
            add_field_width(field);
        // add label if any
        if (has_label && !label_above)
            h_pos = draw_option_label(h_pos, ctrl->opt_group->sublabel_width * ctrl->m_em_unit);

        // BBS: new layout
        // add field
        if (option_set.size() == 1 && option_set.front().opt.full_width)
            break;
        if (!ctrl->opt_group->option_label_at_right) // BBS
            add_field_width(field);
        // add sidetext if any
        // BBS: new layout
        wxCoord offset = 0;
        if (!field->combine_side_text() && (!option.sidetext.empty() || ctrl->opt_group->sidetext_width > 0)) {
            wxCoord h_pos2 = h_pos + dc.GetTextExtent(_(option.sidetext)).x;
            h_pos = draw_text(dc, wxPoint(h_pos, v_pos), _(option.sidetext), nullptr, ctrl->opt_group->sidetext_width * ctrl->m_em_unit);
            offset = h_pos - h_pos2;
        }
        // BBS: new layout
        if (!ctrl->opt_group->option_label_at_right) {
            offset -= ctrl->m_h_gap; h_pos -= offset;
            draw_buttons(field, bmp_rect_id++);
            h_pos += offset;
        }

        if (opt.opt_id != option_set.back().opt_id) //! istead of (opt != option_set.back())
            h_pos += lround(0.6 * ctrl->m_em_unit);

        if (ctrl->opt_group->split_multi_line) { // BBS
            v_pos += ctrl->row_height(og_line, height);
            h_pos = h_pos2;
        }
    }
    if (label_above)
        rect_label = rect_line_label;
}

wxCoord OG_CustomCtrl::CtrlLine::draw_text(wxDC &dc, wxPoint pos, const wxString &text, const wxColour *color, int width, bool is_url/* = false*/, bool is_main/* = false*/)
{
    wxString multiline_text;
    auto size = Label::split_lines(dc, width, text, multiline_text);

    if (!text.IsEmpty()) {
        const wxString& out_text = multiline_text.IsEmpty() ? text : multiline_text;

        if (ctrl->opt_group->split_multi_line && !is_main) { // BBS
            pos.y = pos.y + lround((ctrl->row_height(og_line, height) - size.y) / 2);
        } else {
            pos.y = pos.y + lround((height - size.y) / 2);
        }
        if (width > 0)
            rect_label = wxRect(pos, wxSize(size.x, size.y));

        wxColour old_clr = dc.GetTextForeground();
        wxFont old_font = dc.GetFont();
        wxColor clr_url = StateColor::darkModeColorFor("#009688");
        if (is_focused && is_url) {
        // temporary workaround for the OSX because of strange Bold font behavior on BigSerf
#ifdef __APPLE__
            dc.SetFont(old_font.Underlined());
#else
            dc.SetFont(old_font.Bold().Underlined());
#endif            
            color = &clr_url;
        }
        dc.SetTextForeground(color ? *color :
#ifdef _WIN32
            wxGetApp().get_label_clr_default());
#else
            wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT));
#endif /* _WIN32 */
        dc.DrawText(out_text, pos);
        dc.SetTextForeground(old_clr);
        dc.SetFont(old_font);

        if (width < 1)
            width = size.x;
    }

    return pos.x + width + ctrl->m_h_gap;
}

wxString OG_CustomCtrl::CtrlLine::chip_tooltip() const
{
    switch (show) {
    case LineShow::ShownNotInBambu:
        return _L("Not shown in Bambu Studio. Shown because it differs from the system preset, the object overrides it, "
                  "or you opened it from search.");
    case LineShow::ShownHiddenChanged:
        return _L("You hid this setting. It is shown because its value differs from the system preset, or the object overrides it.");
    case LineShow::ShownHiddenUnsaved:
        return _L("You hid this setting. It is shown because its value is not saved yet.");
    case LineShow::ShownHiddenRevealed:
        return _L("You hid this setting. It is shown because you opened it.");
    case LineShow::Hidden:
    case LineShow::Shown: break;
    }
    return wxString();
}

void OG_CustomCtrl::CtrlLine::draw_chip(wxDC& dc, wxCoord v_pos, wxCoord column_end)
{
    // Colours from tests/mockups/view_modes.html (--chip / --chip-fg), light and dark. The chip is text, so
    // the marker never relies on colour alone; its tooltip says why the line is shown.
    const bool     dark = wxGetApp().dark_mode();
    const wxColour bg   = dark ? wxColour("#352D55") : wxColour("#E8E2F6");
    const wxColour fg   = dark ? wxColour("#D6CDFA") : wxColour("#4A3A86");

    const wxFont   old_font  = dc.GetFont();
    const wxColour old_text  = dc.GetTextForeground();
    const wxPen    old_pen   = dc.GetPen();
    const wxBrush  old_brush = dc.GetBrush();
    wxFont font = Label::Body_10;
    font.MakeBold();
    dc.SetFont(font);

    const int pad_x = ctrl->FromDIP(5);
    const int pad_y = ctrl->FromDIP(1);
    int       left  = (rect_label.IsEmpty() ? column_end : rect_label.GetRight()) + ctrl->FromDIP(6);
    const bool by_user = shown_although_hidden(show);
    wxString   text    = by_user ? _CTX(L_CONTEXT("Hidden", "Settings view"), "Settings view") : _L("Not in Bambu Studio");
    wxSize     ts      = dc.GetTextExtent(text);
    if (left + ts.x + 2 * pad_x > column_end) {
        text = by_user ? text.Left(1) : wxString("E"); // EdgeSlicer
        ts   = dc.GetTextExtent(text);
    }
    const int w = ts.x + 2 * pad_x;
    const int h = ts.y + 2 * pad_y;
    if (left + w > column_end)
        left = std::max(rect_label.IsEmpty() ? 0 : rect_label.GetLeft(), column_end - w);
    const int top = v_pos + std::max(0, int(height - h) / 2);
    rect_chip     = wxRect(left, top, w, h);

    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(bg));
    dc.DrawRoundedRectangle(rect_chip, h / 2.0);
    dc.SetTextForeground(fg);
    dc.DrawText(text, left + pad_x, top + pad_y);

    dc.SetFont(old_font);
    dc.SetTextForeground(old_text);
    dc.SetPen(old_pen);
    dc.SetBrush(old_brush);
}

wxPoint OG_CustomCtrl::CtrlLine::draw_blinking_bmp(wxDC& dc, wxPoint pos, bool is_blinking)
{
    wxBitmap bmp_blinking = create_scaled_bitmap(is_blinking ? "blank_16" : "empty", ctrl);
    wxCoord h_pos = pos.x;
    wxCoord v_pos = pos.y + lround((height - get_bitmap_size(bmp_blinking).GetHeight()) / 2);

    dc.DrawBitmap(bmp_blinking, h_pos, v_pos);

    int bmp_dim = get_bitmap_size(bmp_blinking).GetWidth();

    h_pos += bmp_dim + ctrl->m_h_gap;
    return wxPoint(h_pos, v_pos);
}

wxPoint OG_CustomCtrl::CtrlLine::draw_act_bmps(wxDC& dc, wxPoint pos, const wxBitmap& bmp_undo_to_sys, const wxBitmap& bmp_undo, bool is_blinking, size_t rect_id)
{
#ifndef DISABLE_BLINKING
    pos = draw_blinking_bmp(dc, pos, is_blinking);
#else
    if (ctrl->opt_group->split_multi_line) { // BBS
        const std::vector<Option> &option_set = og_line.get_options();
        if (option_set.size() > 1)
            pos.y += lround(((height - ctrl->m_v_gap + ctrl->m_v_gap2) / option_set.size() - get_bitmap_size(bmp_undo).GetHeight()) / 2);
        else
            pos.y += lround((height - get_bitmap_size(bmp_undo).GetHeight()) / 2);
    } else {
        pos.y += lround((height - get_bitmap_size(bmp_undo).GetHeight()) / 2);
    }
#endif
    wxCoord h_pos = pos.x - ctrl->m_h_gap;  // Orca: adjust position to the left
    wxCoord v_pos = pos.y;

#ifndef DISABLE_UNDO_SYS
    //BBS: GUI refactor
    dc.DrawBitmap(bmp_undo_to_sys, h_pos, v_pos);

    int bmp_dim = get_bitmap_size(bmp_undo_to_sys).GetWidth();
    rects_undo_to_sys_icon[rect_id] = wxRect(h_pos, v_pos, bmp_dim, bmp_dim);

    h_pos += bmp_dim + ctrl->m_h_gap;
#endif
    dc.DrawBitmap(og_line.undo_to_sys ? bmp_undo_to_sys : bmp_undo, h_pos, v_pos);

    int bmp_dim2 = get_bitmap_size(bmp_undo).GetWidth();
    (og_line.undo_to_sys ? rects_undo_to_sys_icon[rect_id] : rects_undo_icon[rect_id]) = wxRect(h_pos, v_pos, bmp_dim2, bmp_dim2);

    h_pos += bmp_dim2 + ctrl->m_h_gap;

    return wxPoint(h_pos, v_pos);
}

wxCoord OG_CustomCtrl::CtrlLine::draw_edit_bmp(wxDC &dc, wxPoint pos, const wxBitmap& bmp_edit)
{
    const wxCoord h_pos = pos.x + ctrl->m_h_gap;
    const wxCoord v_pos = pos.y;
    const int bmp_w = bmp_edit.GetWidth();
    rects_edit_icon.emplace_back(wxRect(h_pos, v_pos, bmp_w, bmp_w));

    dc.DrawBitmap(bmp_edit, h_pos, v_pos);

    return h_pos + bmp_w + ctrl->m_h_gap;
}

bool OG_CustomCtrl::CtrlLine::launch_browser() const
{
    if (!is_focused || og_line.label_path.empty())
        return false;

    return OptionsGroup::launch_browser(og_line.label_path);
}

} // GUI
} // Slic3r
