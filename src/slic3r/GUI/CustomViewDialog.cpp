#include "CustomViewDialog.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "Tab.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/SegmentedToggle.hpp"
#include "Widgets/StateColor.hpp"
#include "Widgets/TextInput.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <wx/dcclient.h>
#include <wx/filedlg.h>
#include <wx/sizer.h>

#include <algorithm>

namespace Slic3r { namespace GUI {

using Tick = CustomViewEditor::Tick;

namespace {

wxColour themed(const char* colour) { return StateColor::darkModeColorFor(wxColour(colour)); }

wxString row_name(const Line& line)
{
    if (!line.label.empty())
        return line.label;
    const ConfigOptionDef& option = line.get_options().front().opt;
    for (const std::string& label : {option.label, option.full_label})
        if (!label.empty())
            return _(label);
    return from_u8(option.opt_key);
}

// The tab's pages with every setting of them, also those the printer or another setting hides now.
void read_tab(Tab& tab, std::vector<CustomViewCatalogue::Page>& pages, std::vector<CustomViewNames::Page>& names)
{
    const bool                  developer = wxGetApp().developer_mode_on();
    const std::set<std::string> changed   = tab.changed_settings();
    for (const PageShp& page : tab.get_pages()) {
        // One page stands for all extruders.
        if (std::any_of(pages.begin(), pages.end(), [&](const auto& listed) { return listed.key == page->view_key; }))
            continue;
        CustomViewCatalogue::Page p{page->view_key, {}};
        CustomViewNames::Page     p_names{page->view_key == extruder_page_view_key ? _L("Extruder") : Tab::translate_category(page->title(), tab.type()), {}};
        for (const ConfigOptionsGroupShp& group : page->m_optgroups) {
            if (group->is_legend_line())
                continue;
            CustomViewCatalogue::Section s{group->view_key, {}};
            CustomViewNames::Section     s_names{group->title.empty() ? _L("Settings") : _(group->title), {}, {}};
            bool                         developer_only = false;
            for (const Line& line : group->get_lines()) {
                if (line.is_separator() || line.get_options().empty())
                    continue;
                // Developer settings are there in Developer mode only.
                if (!developer && line_mode(line) == comDevelop) {
                    developer_only = true;
                    continue;
                }
                s.rows.push_back({line_option_ids(line), line_mode(line)});
                s_names.rows.push_back(row_name(line));
                s_names.changed.push_back(std::any_of(s.rows.back().ids.begin(), s.rows.back().ids.end(), [&](const std::string& id) {
                    return changed.count(SettingsViewKeys::base_key(id)) != 0;
                }));
            }
            if (s.rows.empty() && developer_only)
                continue;
            p.sections.push_back(std::move(s));
            p_names.sections.push_back(std::move(s_names));
        }
        pages.push_back(std::move(p));
        names.push_back(std::move(p_names));
    }
}

} // namespace

CustomViewCatalogue read_custom_view_catalogue(CustomViewNames& names)
{
    GUI_App&            app = wxGetApp();
    CustomViewCatalogue catalogue;
    const auto          read = [&](Preset::Type type, CustomViewKind of, std::vector<CustomViewCatalogue::Page>& pages) {
        if (Tab* tab = app.get_tab(type); tab != nullptr && tab->custom_view_kind() == of)
            read_tab(*tab, pages, names.pages[of]);
    };
    read(Preset::TYPE_PRINT, CustomViewKind::Process, catalogue.process);
    read(Preset::TYPE_FILAMENT, CustomViewKind::Filament, catalogue.filament);
    read(Preset::TYPE_PRINTER, CustomViewKind::Printer, catalogue.printer);
    // The page of the object tabs that the Process tab does not have. Its settings are copies of the others.
    if (!catalogue.process.empty())
        if (Tab* objects = app.get_model_tab(); objects != nullptr)
            for (const PageShp& own : objects->get_pages())
                if (std::none_of(catalogue.process.begin(), catalogue.process.end(), [&](const auto& listed) { return listed.key == own->view_key; })) {
                    catalogue.process.push_back({own->view_key, {}});
                    names.pages[CustomViewKind::Process].push_back({Tab::translate_category(own->title(), objects->type()), {}});
                }
    return catalogue;
}

// ------------------------------------------------------------------------------------------------ the tree

CustomViewTree::CustomViewTree(wxWindow* parent, CustomViewEditor& editor, const CustomViewNames& names)
    : wxVListBox(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE)
    , m_editor(editor)
    , m_names(names)
    , m_box_on(this, "check_on", 18)
    , m_box_part(this, "check_half", 18)
    , m_box_off(this, "check_off", 18)
{
    SetName(_L("Settings"));
    SetBackgroundColour(themed("#FFFFFF"));
    SetFont(Label::Body_13);
    Bind(wxEVT_KEY_DOWN, &CustomViewTree::on_key, this);
    Bind(wxEVT_LEFT_DOWN, &CustomViewTree::on_left_down, this);
    Bind(wxEVT_LEFT_DCLICK, &CustomViewTree::on_left_down, this);
}

void CustomViewTree::show_kind(CustomViewKind kind)
{
    m_kind = kind;
    rebuild();
    SetSelection(m_items.empty() ? wxNOT_FOUND : 0);
}

void CustomViewTree::set_filter(const wxString& text)
{
    m_filter = text.Lower().Trim().Trim(false);
    rebuild();
}

void CustomViewTree::update() { Refresh(); }

void CustomViewTree::rebuild()
{
    const int  selected = GetSelection();
    const Item keep     = selected >= 0 && selected < int(m_items.size()) ? m_items[selected] : Item();
    m_items.clear();
    const auto  found = m_names.pages.find(m_kind);
    const auto& cat   = m_editor.catalogue().pages(m_kind);
    if (found != m_names.pages.end()) {
        const auto matches = [this](const wxString& name) { return name.Lower().Contains(m_filter); };
        for (int p = 0; p < int(found->second.size()); ++p) {
            const CustomViewNames::Page& page       = found->second[p];
            const bool                   whole_page = m_filter.empty() || matches(page.title);
            std::vector<Item>            below;
            for (int s = 0; s < int(page.sections.size()); ++s) {
                const CustomViewNames::Section& section = page.sections[s];
                const bool        whole = whole_page || matches(section.title);
                std::vector<Item> rows;
                for (int r = 0; r < int(section.rows.size()); ++r)
                    // Also by the setting's key, as the search does.
                    if (whole || matches(section.rows[r]) || matches(from_u8(cat[p].sections[s].rows[r].key())))
                        rows.push_back({p, s, r});
                if (!whole && rows.empty())
                    continue;
                below.push_back({p, s, -1});
                // While filtering, what matched is in view.
                if (m_filter.empty() ? is_open({p, s, -1}) : !whole || is_open({p, s, -1}))
                    below.insert(below.end(), rows.begin(), rows.end());
            }
            if (!whole_page && below.empty())
                continue;
            m_items.push_back({p, -1, -1});
            if (m_filter.empty() ? is_open({p, -1, -1}) : !whole_page || is_open({p, -1, -1}))
                m_items.insert(m_items.end(), below.begin(), below.end());
        }
    }
    SetItemCount(m_items.size());
    int at = int(std::find(m_items.begin(), m_items.end(), keep) - m_items.begin());
    if (at == int(m_items.size())) // folded away: its page
        at = int(std::find(m_items.begin(), m_items.end(), Item{keep.page, -1, -1}) - m_items.begin());
    SetSelection(at < int(m_items.size()) ? at : m_items.empty() ? wxNOT_FOUND : 0);
    Refresh();
}

void CustomViewTree::go_to_page(const std::string& key)
{
    const auto& pages = m_editor.catalogue().pages(m_kind);
    for (int p = 0; p < int(pages.size()); ++p)
        if (pages[p].key == key) {
            set_open({p, -1, -1}, true);
            const auto at = std::find(m_items.begin(), m_items.end(), Item{p, -1, -1});
            if (at != m_items.end()) {
                SetSelection(int(at - m_items.begin()));
                ScrollToRow(size_t(at - m_items.begin()));
            }
            return;
        }
}

int CustomViewTree::selected_page() const
{
    const int selected = GetSelection();
    return selected >= 0 && selected < int(m_items.size()) ? m_items[selected].page : -1;
}

void CustomViewTree::rescale()
{
    m_box_on.msw_rescale();
    m_box_part.msw_rescale();
    m_box_off.msw_rescale();
    RefreshAll();
}

Tick CustomViewTree::tick_of(const Item& item) const
{
    if (item.row >= 0)
        return m_editor.row_ticked(m_kind, item.page, item.section, item.row) ? Tick::On : Tick::Off;
    return item.section >= 0 ? m_editor.section_tick(m_kind, item.page, item.section) : m_editor.page_tick(m_kind, item.page);
}

wxString CustomViewTree::name_of(const Item& item) const
{
    const CustomViewNames::Page& page = m_names.pages.at(m_kind)[item.page];
    return item.row >= 0 ? page.sections[item.section].rows[item.row] : item.section >= 0 ? page.sections[item.section].title : page.title;
}

wxString CustomViewTree::note_of(const Item& item) const
{
    if (item.row >= 0)
        return m_names.pages.at(m_kind)[item.page].sections[item.section].changed[item.row] &&
                       m_editor.row_hidden_by_user(m_kind, item.page, item.section, item.row) ?
                   _L("changed: stays visible") :
                   wxString();
    if (item.section >= 0)
        return wxString();
    if (m_editor.catalogue().pages(m_kind)[item.page].sections.empty())
        return _L("on objects and parts");
    const int hidden = m_editor.hidden_on_page(m_kind, item.page);
    return hidden == 0 ? wxString() : wxString::Format(_L_PLURAL("%d hidden", "%d hidden", hidden), hidden);
}

bool CustomViewTree::can_open(const Item& item) const
{
    if (item.row >= 0)
        return false;
    const auto& page = m_editor.catalogue().pages(m_kind)[item.page];
    return item.section >= 0 ? !page.sections[item.section].rows.empty() : !page.sections.empty();
}

bool CustomViewTree::is_open(const Item& item) const
{
    const auto kind = m_open.find(m_kind);
    if (kind == m_open.end())
        return false;
    const auto it = kind->second.find({item.page, item.section});
    return it != kind->second.end() && it->second;
}

void CustomViewTree::set_open(const Item& item, bool open)
{
    m_open[m_kind][{item.page, item.section}] = open;
    rebuild();
}

void CustomViewTree::click(const Item& item)
{
    const bool done = item.row >= 0     ? m_editor.click_row(m_kind, item.page, item.section, item.row) :
                      item.section >= 0 ? m_editor.click_section(m_kind, item.page, item.section) :
                                          m_editor.click_page(m_kind, item.page);
    Refresh();
    if (on_click)
        on_click(done);
}

wxCoord CustomViewTree::OnMeasureItem(size_t) const { return FromDIP(26); }

wxRect CustomViewTree::arrow_rect(const wxRect& row, const Item& item) const
{
    return wxRect(row.x + FromDIP(4 + 22 * item.depth()), row.y, FromDIP(20), row.height);
}

wxRect CustomViewTree::box_rect(const wxRect& row, const Item& item) const
{
    return wxRect(arrow_rect(row, item).GetRight() + 1, row.y, FromDIP(24), row.height);
}

void CustomViewTree::OnDrawBackground(wxDC& dc, const wxRect& rect, size_t n) const
{
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(IsSelected(n) ? themed(HasFocus() ? "#BFE1DE" : "#E5F0EE") : GetBackgroundColour()));
    dc.DrawRectangle(rect);
}

void CustomViewTree::OnDrawItem(wxDC& dc, const wxRect& rect, size_t n) const
{
    if (n >= m_items.size())
        return;
    const Item& item = m_items[n];
    const Tick  tick = tick_of(item);

    if (can_open(item)) {
        const bool    open  = !m_filter.empty() ? n + 1 < m_items.size() && m_items[n + 1].depth() > item.depth() : is_open(item);
        const wxRect  arrow = arrow_rect(rect, item);
        const wxPoint mid(arrow.x + arrow.width / 2, arrow.y + arrow.height / 2);
        const int     u = FromDIP(4);
        dc.SetPen(wxPen(themed("#6B6B6B"), std::max(1, FromDIP(1))));
        if (open) {
            dc.DrawLine(mid.x - u, mid.y - u / 2, mid.x, mid.y + u / 2);
            dc.DrawLine(mid.x, mid.y + u / 2, mid.x + u + 1, mid.y - u / 2 - 1);
        } else {
            dc.DrawLine(mid.x - u / 2, mid.y - u, mid.x + u / 2, mid.y);
            dc.DrawLine(mid.x + u / 2, mid.y, mid.x - u / 2 - 1, mid.y + u + 1);
        }
    }

    const wxBitmap& box  = (tick == Tick::On ? m_box_on : tick == Tick::Part ? m_box_part : m_box_off).bmp();
    const wxRect    at   = box_rect(rect, item);
    const wxSize    size = ScalableBitmap::GetBmpSize(box);
    dc.DrawBitmap(box, at.x, at.y + (at.height - size.y) / 2, true);

    const wxString note = note_of(item);
    int            end  = rect.GetRight() - FromDIP(10);
    if (!note.empty()) {
        dc.SetFont(Label::Body_12);
        dc.SetTextForeground(themed(item.row >= 0 ? "#009688" : "#6B6B6B"));
        const wxSize extent = dc.GetTextExtent(note);
        end -= extent.x;
        dc.DrawText(note, end, rect.y + (rect.height - extent.y) / 2);
        end -= FromDIP(10);
    }
    dc.SetFont(item.depth() == 0 ? Label::Head_13 : Label::Body_13);
    dc.SetTextForeground(themed(tick == Tick::Off ? "#6B6B6B" : "#262E30"));
    const int      left = at.GetRight() + FromDIP(4);
    const wxString text = wxControl::Ellipsize(name_of(item), dc, wxELLIPSIZE_END, std::max(1, end - left));
    dc.DrawText(text, left, rect.y + (rect.height - dc.GetCharHeight()) / 2);
}

void CustomViewTree::on_left_down(wxMouseEvent& event)
{
    const int n = VirtualHitTest(event.GetY());
    if (n >= 0 && n < int(m_items.size())) {
        const Item   item = m_items[n];
        const wxRect row  = GetItemRect(size_t(n));
        SetFocus();
        SetSelection(n);
        if (box_rect(row, item).Contains(event.GetPosition())) {
            click(item);
            return;
        }
        if (can_open(item) && (event.LeftDClick() || arrow_rect(row, item).Contains(event.GetPosition())))
            set_open(item, !is_open(item));
        return;
    }
    event.Skip();
}

void CustomViewTree::on_key(wxKeyEvent& event)
{
    const int selected = GetSelection();
    if (event.GetKeyCode() == WXK_TAB) {
        Navigate(event.ShiftDown() ? wxNavigationKeyEvent::IsBackward : wxNavigationKeyEvent::IsForward);
        return;
    }
    if (selected < 0 || selected >= int(m_items.size()) || event.HasAnyModifiers()) {
        event.Skip();
        return;
    }
    const Item item = m_items[selected];
    switch (event.GetKeyCode()) {
    case WXK_SPACE: click(item); return;
    case WXK_RIGHT:
        if (can_open(item) && !is_open(item))
            set_open(item, true);
        else if (selected + 1 < int(m_items.size()) && m_items[selected + 1].depth() > item.depth())
            SetSelection(selected + 1);
        return;
    case WXK_LEFT:
        if (is_open(item))
            set_open(item, false);
        else
            for (int up = selected - 1; up >= 0; --up)
                if (m_items[up].depth() < item.depth()) {
                    SetSelection(up);
                    break;
                }
        return;
    default: event.Skip();
    }
}

std::vector<AgentRegion> CustomViewTree::agent_regions() const
{
    std::vector<AgentRegion> regions;
    const int                height = OnMeasureItem(0);
    const int                width  = GetClientSize().x;
    const int                first  = int(GetVisibleRowsBegin());
    for (int n = 0; n < int(m_items.size()); ++n) {
        const Item&  item = m_items[n];
        const wxRect row(0, (n - first) * height, width, height);
        const Tick   tick = tick_of(item);
        AgentRegion  box;
        box.kind    = item.depth() == 0 ? "view_page" : item.depth() == 1 ? "view_section" : "view_setting";
        box.label   = name_of(item);
        box.value   = tick == Tick::Part ? wxString("partly") : wxString();
        if (const wxString note = note_of(item); !note.empty())
            box.value += (box.value.empty() ? "" : ", ") + note;
        box.checked = tick == Tick::On ? 1 : tick == Tick::Off ? 0 : -1;
        box.rect    = row;
        const wxRect at = box_rect(row, item);
        box.at      = wxPoint(at.x + at.width / 2, at.y + at.height / 2);
        regions.push_back(std::move(box));
        if (can_open(item)) {
            AgentRegion arrow;
            arrow.kind  = "view_fold";
            arrow.label = name_of(item);
            arrow.value = n + 1 < int(m_items.size()) && m_items[n + 1].depth() > item.depth() ? "open" : "closed";
            arrow.rect  = arrow_rect(row, item);
            arrow.at    = wxPoint(arrow.rect.x + arrow.rect.width / 2, arrow.rect.y + arrow.rect.height / 2);
            regions.push_back(std::move(arrow));
        }
    }
    return regions;
}

// ---------------------------------------------------------------------------------------------- the window

CustomViewDialog::CustomViewDialog(wxWindow* parent, CustomViewKind kind, const std::string& page)
    : DPIDialog(parent, wxID_ANY, _L("Customize view"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
{
    SetBackgroundColour(*wxWHITE);

    GUI_App&            app       = wxGetApp();
    CustomViewCatalogue catalogue = read_custom_view_catalogue(m_names);
    for (CustomViewKind of : {CustomViewKind::Process, CustomViewKind::Filament, CustomViewKind::Printer})
        if (!catalogue.pages(of).empty())
            m_kinds.push_back(of);

    app.custom_view().refresh(); // another EdgeSlicer may have changed it
    CustomViewLayout layout = app.custom_view().layout();
    layout.base             = app.custom_view().has_layout() || app.get_view_choice() == ViewChoice::Custom ? app.custom_view_base() : app.get_view_choice();
    m_editor = std::make_unique<CustomViewEditor>(std::move(catalogue), layout, app.developer_mode_on(),
                                                  app.preset_bundle != nullptr && app.preset_bundle->is_bbl_vendor());

    const int gap = FromDIP(10);
    auto*     top = new wxBoxSizer(wxVERTICAL);

    auto* tools = new wxBoxSizer(wxHORIZONTAL);
    auto* from  = new Label(this, Label::Body_13, _L("Start from"));
    m_base      = new ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(150), -1), 0, nullptr, wxCB_READONLY);
    m_base->SetName(_L("Start from"));
    m_base->SetToolTip(_L("The view this one is made from. What you hide and add stays when you choose another one."));
    m_base->Append(_L("Basic"));
    m_base->Append(_L("Advanced"));
    m_base->Append("Bambu"); // a name, not translated
    m_filter = new TextInput(this, wxEmptyString, wxEmptyString, "search", wxDefaultPosition, wxSize(FromDIP(200), -1));
    m_filter->GetTextCtrl()->SetHint(_L("Filter settings"));
    m_filter->SetName(_L("Filter settings"));
    m_filter->GetTextCtrl()->SetName(_L("Filter settings"));
    m_undo = new Button(this, _L("Undo"));
    m_undo->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    m_undo->SetToolTip("Ctrl+Z");
    m_redo = new Button(this, _L("Redo"));
    m_redo->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    m_redo->SetToolTip("Ctrl+Y");
    tools->Add(from, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
    tools->Add(m_base, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    tools->Add(m_filter, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    tools->Add(m_undo, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
    tools->Add(m_redo, 0, wxALIGN_CENTER_VERTICAL);
    top->Add(tools, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap);

    std::vector<wxString> kinds;
    for (CustomViewKind of : m_kinds)
        kinds.push_back(of == CustomViewKind::Process ? _L("Process") : of == CustomViewKind::Filament ? _L("Filament") : _L("Printer"));
    m_kind = new SegmentedToggle(this, kinds, 0, SegmentedToggle::Style::Pill);
    auto* import_button = new Button(this, _L("Import") + dots);
    import_button->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    import_button->SetToolTip(_L("Load a layout from a file. It is used when you click OK or Apply."));
    auto* export_button = new Button(this, _L("Export") + dots);
    export_button->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    export_button->SetToolTip(_L("Save the layout shown here to a file."));
    auto* kind_row = new wxBoxSizer(wxHORIZONTAL);
    kind_row->Add(m_kind, 0, wxALIGN_CENTER_VERTICAL);
    kind_row->AddStretchSpacer(1);
    kind_row->Add(import_button, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, gap);
    kind_row->Add(export_button, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
    top->Add(kind_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap);

    m_tree = new CustomViewTree(this, *m_editor, m_names);
    m_tree->SetMinSize(wxSize(FromDIP(520), FromDIP(380)));
    top->Add(m_tree, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap);

    m_message = new Label(this, Label::Body_12, wxEmptyString);
    m_message->SetForegroundColour(wxColour("#6B6B6B"));
    top->Add(m_message, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap);

    auto* bottom = new wxBoxSizer(wxHORIZONTAL);
    m_reset_page = new Button(this, _L("Reset this page"));
    m_reset_page->SetStyle(ButtonStyle::Regular, ButtonType::Choice);
    auto* reset_all = new Button(this, _L("Reset all"));
    reset_all->SetStyle(ButtonStyle::Regular, ButtonType::Choice);
    auto* buttons = new DialogButtons(this, {"OK", "Apply", "Cancel"});
    bottom->Add(m_reset_page, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, gap);
    bottom->Add(reset_all, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, gap);
    bottom->AddSpacer(FromDIP(20));
    bottom->AddStretchSpacer(1);
    bottom->Add(buttons, 0, wxALIGN_CENTER_VERTICAL);
    top->Add(bottom, 0, wxEXPAND | wxTOP | wxBOTTOM, FromDIP(4));

    m_base->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) {
        m_editor->set_base(ViewChoice(m_base->GetSelection()));
        refresh();
    });
    m_filter->GetTextCtrl()->Bind(wxEVT_TEXT, [this](wxCommandEvent& event) {
        m_tree->set_filter(m_filter->GetTextCtrl()->GetValue());
        event.Skip();
    });
    m_undo->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        m_editor->undo();
        refresh();
    });
    m_redo->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        m_editor->redo();
        refresh();
    });
    import_button->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { import_layout(); });
    export_button->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { export_layout(); });
    m_kind->bindSelectionCallback([this](int index) { m_tree->show_kind(m_kinds[index]); });
    m_tree->on_click = [this](bool done) {
        refresh();
        if (!done)
            m_message->SetLabel(_L("One page has to stay visible."));
    };
    m_reset_page->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (const int selected = m_tree->selected_page(); selected >= 0)
            m_editor->reset_page(m_tree->kind(), size_t(selected));
        refresh();
    });
    reset_all->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        MessageDialog ask(this, _L("Show everything again that you hid, in the process, filament and printer settings?"), _L("Reset all"),
                          wxYES_NO | wxICON_QUESTION);
        if (ask.ShowModal() == wxID_YES)
            m_editor->reset_all();
        refresh();
    });
    buttons->GetOK()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        apply();
        EndModal(wxID_OK);
    });
    buttons->GetAPPLY()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        apply();
        refresh();
    });
    buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
    Bind(wxEVT_CHAR_HOOK, &CustomViewDialog::on_char_hook, this);

    const auto shown = std::find(m_kinds.begin(), m_kinds.end(), kind);
    const int  index = shown == m_kinds.end() ? 0 : int(shown - m_kinds.begin());
    if (!m_kinds.empty()) {
        m_kind->setSelected(index);
        m_tree->show_kind(m_kinds[index]);
        m_tree->go_to_page(page);
    }

    refresh();
    SetSizer(top);
    top->SetSizeHints(this);
    SetSize(wxSize(FromDIP(600), FromDIP(640)));
    CenterOnParent();
    wxGetApp().UpdateDlgDarkUI(this);
    m_tree->SetFocus();
}

void CustomViewDialog::refresh()
{
    if (m_base->GetSelection() != int(m_editor->layout().base))
        m_base->SetSelection(int(m_editor->layout().base));
    m_undo->Enable(m_editor->can_undo());
    m_redo->Enable(m_editor->can_redo());
    m_message->SetLabel(wxGetApp().get_view_choice() == ViewChoice::Custom ?
                            wxString() :
                            _L("OK and Apply also switch the settings to the Custom view."));
    m_tree->update();
}

void CustomViewDialog::apply() { wxGetApp().apply_custom_view(m_editor->layout()); }

static wxString layout_files() { return _L("Settings view layout") + " (*.json)|*.json"; }

void CustomViewDialog::import_layout()
{
    wxFileDialog pick(this, _L("Import a settings view layout"), from_u8(wxGetApp().app_config->get_last_dir()), wxEmptyString, layout_files(),
                      wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (pick.ShowModal() != wxID_OK)
        return;
    CustomViewFile::Content content;
    switch (CustomViewFile::import_file(into_u8(pick.GetPath()), content)) {
    case CustomViewFile::ImportError::Unreadable: show_error(this, _L("The file cannot be read.")); return;
    case CustomViewFile::ImportError::NoLayout: show_error(this, _L("The file holds no settings view layout.")); return;
    case CustomViewFile::ImportError::None: break;
    }
    m_editor->replace(content.layout);
    refresh();
    m_message->SetLabel(content.version > CustomViewFile::version ?
                            _L("The layout comes from a newer EdgeSlicer. What this version does not know is left out.") :
                            _L("The layout is loaded. Click OK or Apply to use it, Undo to take it back."));
}

void CustomViewDialog::export_layout()
{
    wxFileDialog pick(this, _L("Export the settings view layout"), from_u8(wxGetApp().app_config->get_last_dir()), "settings_view.json", layout_files(),
                      wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
    if (pick.ShowModal() != wxID_OK)
        return;
    std::string why;
    if (!CustomViewFile::export_file(into_u8(pick.GetPath()), m_editor->layout(), &why))
        show_error(this, _L("The file could not be saved.") + "\n\n" + from_u8(why));
}

void CustomViewDialog::on_char_hook(wxKeyEvent& event)
{
    const bool typing = m_filter->GetTextCtrl()->HasFocus();
    if (event.ControlDown() && !event.AltDown()) {
        const int key = event.GetKeyCode();
        if (key == 'F') {
            m_filter->GetTextCtrl()->SetFocus();
            m_filter->GetTextCtrl()->SelectAll();
            return;
        }
        // In the filter field they are the text's own.
        if (!typing && (key == 'Z' || key == 'Y')) {
            if (key == 'Y' || event.ShiftDown())
                m_editor->redo();
            else
                m_editor->undo();
            refresh();
            return;
        }
    }
    if (typing && event.GetKeyCode() == WXK_DOWN) {
        m_tree->SetFocus();
        return;
    }
    event.Skip();
}

void CustomViewDialog::on_dpi_changed(const wxRect&)
{
    m_base->Rescale();
    m_filter->Rescale();
    m_tree->SetMinSize(wxSize(FromDIP(520), FromDIP(380)));
    m_tree->rescale();
    Layout();
    Fit();
    Refresh();
}

void show_custom_view_dialog(wxWindow* from, CustomViewKind kind, const std::string& page)
{
    wxWindow* parent = from != nullptr ? wxGetTopLevelParent(from) : nullptr;
    CustomViewDialog dialog(parent != nullptr ? parent : static_cast<wxWindow*>(wxGetApp().mainframe), kind, page);
    dialog.ShowModal();
}

}} // namespace Slic3r::GUI
