// The UI inspector. See UiInspector.hpp for what this part of OrcaSlicer #17819 holds and leaves out.
// Function names and their order follow upstream's UiInspector.cpp, so more of it can be brought over in place.
//
// Edge: our widgets differ from upstream's. There is no LabeledCheckBox, MultiSwitchButton, CustomHitTargets or
// labelled SwitchButton, a CheckBox has no readable half state, a TabCtrl gives its items' texts and not its
// buttons, and the main frame has no menu_item_label(); the code for those is left out or reads what ours offer.
// A field that holds a secret shows no value (holds_secret()), which upstream leaves to each dialog.

#include "libslic3r/AsciiCtype.hpp"
#include "UiInspector.hpp"

#include "ModalTracker.hpp"
#include "UiRefs.hpp"
#include "WindowNames.hpp"
#include "McpSettingRules.hpp"

#include "slic3r/GUI/AgentRegions.hpp"
#include "slic3r/GUI/BBLTopbar.hpp"
#include "slic3r/GUI/Calibration.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/CustomViewDialog.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/ExtraRenderers.hpp"
#include "slic3r/GUI/FavoriteFilamentsUI.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Monitor.hpp"
#include "slic3r/GUI/PersonOnly.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PretendPrinter.hpp"
#include "slic3r/GUI/ReleaseNote.hpp"
#include "slic3r/GUI/Showcase/ShowcaseView.hpp"
#include "slic3r/GUI/SkipObjectsDialog.hpp"
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"
#include "slic3r/GUI/Widgets/CheckBox.hpp"
#include "slic3r/GUI/Widgets/ComboBox.hpp"
#include "slic3r/GUI/Widgets/DropDown.hpp"
#include "slic3r/GUI/Widgets/RadioGroup.hpp"
#include "slic3r/GUI/Widgets/ScrolledWindow.hpp"
#include "slic3r/GUI/Widgets/SideButton.hpp"
#include "slic3r/GUI/Widgets/SpinInput.hpp"
#include "slic3r/GUI/Widgets/SwitchButton.hpp"
#include "slic3r/GUI/Widgets/TabCtrl.hpp"
#include "slic3r/GUI/Widgets/TabWrap.hpp"
#include "slic3r/GUI/Widgets/TempInput.hpp"
#include "slic3r/GUI/Widgets/TextInput.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <wx/anybutton.h>
#include <wx/arrstr.h>
#include <wx/aui/framemanager.h> // before floatpane.h, which names wxAuiManager without declaring it
#include <wx/aui/floatpane.h>
#include <wx/aui/auibar.h>
#include <wx/bookctrl.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/checklst.h>
#include <wx/choice.h>
#include <wx/colordlg.h>
#include <wx/combobox.h>
#include <wx/ctrlsub.h>
#include <wx/dataview.h>
#include <wx/dialog.h>
#include <wx/dirdlg.h>
#include <wx/filedlg.h>
#include <wx/fontdlg.h>
#include <wx/gdicmn.h>
#include <wx/glcanvas.h>
#include <wx/grid.h>
#include <wx/html/htmlwin.h>
#include <wx/listbox.h>
#include <wx/listctrl.h>
#include <wx/menu.h>
#include <wx/msgdlg.h>
#include <wx/popupwin.h>
#include <wx/radiobut.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/simplebook.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/event.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/tglbtn.h>
#include <wx/toplevel.h>
#include <wx/utils.h>
#include <wx/variant.h>
#include <wx/webview.h>
#include <wx/window.h>

#include <imgui/imgui_internal.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstddef>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

std::string inspector_lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](char c) { return Slic3r::ascii_tolower(c); });
    return s;
}

std::string short_class(const wxWindow* w)
{
    std::string c = class_name(w);
    if (const auto lt = c.find('<'); lt != std::string::npos)
        c = c.substr(0, lt);
    if (const auto colon = c.rfind("::"); colon != std::string::npos)
        c = c.substr(colon + 2);
    return c;
}

// A name wx gives every window of a class, or the window's class itself: it says nothing.
bool is_default_name(const std::string& name, const wxWindow* w)
{
    // wx's *NameStr defaults (wxPanelNameStr, wxGaugeNameStr, wxStaticBoxNameStr...).
    static const std::set<std::string> defaults{
        "panel",        "frame",         "dialog",         "button",      "text",          "staticText",  "checkbox",     "check",
        "radioButton",  "radioBox",      "comboBox",       "choice",      "listBox",       "GLCanvas",    "notebook",     "wxSpinCtrl",
        "wxSpinCtrlDouble", "wxSpinButton", "slider",      "scrollBar",   "scrolledWindow", "bitmapButton", "toggle",     "staticBitmap",
        "staticBox",    "groupBox",      "gauge",          "hyperlink",   "dataviewCtrl",  "listCtrl",    "treeCtrl",     "grid",
        "htmlWindow",   "richText",      "searchCtrl",     "filepicker",  "dirpicker",     "colourpicker", "fontpicker",  "calendar",
        "datectrl",     "timectrl",      "webView",        "wxWebView",   "staticLine",    "splitter",    "toolbar",      "statusBar",
        "control",      "auiToolBar",    "simplebook",     "book",        "listbook",      "choicebook",  "treebook",     "toolbook",
        "collapsiblePane", "animationctrl", "activityindicator", "wxHeaderCtrl", "mediaCtrl", ""};
    return defaults.count(name) != 0 || name == short_class(w);
}

// A web address without what may identify the person: the query and the fragment.
std::string without_query(std::string url)
{
    if (const auto cut = url.find_first_of("?#"); cut != std::string::npos)
        url.erase(cut);
    return url;
}

} // namespace

std::string kind_of(wxWindow* w)
{
    if (dynamic_cast<wxPopupWindow*>(w) != nullptr)
        return "popup";
    if (dynamic_cast<wxDialog*>(w) != nullptr)
        return "dialog";
    if (dynamic_cast<wxTopLevelWindow*>(w) != nullptr)
        return "window";
    if (dynamic_cast<wxGLCanvas*>(w) != nullptr)
        return "canvas";
    if (dynamic_cast<wxWebView*>(w) != nullptr)
        return "webview";
    // Our SwitchButton and CheckBox are bitmap toggle buttons: tested before the buttons they derive from.
    if (dynamic_cast<::SwitchButton*>(w) != nullptr)
        return "switch";
    if (dynamic_cast<wxCheckBox*>(w) != nullptr || dynamic_cast<::CheckBox*>(w) != nullptr)
        return "checkbox";
    if (dynamic_cast<wxBitmapToggleButton*>(w) != nullptr || dynamic_cast<wxToggleButton*>(w) != nullptr)
        return "toggle";
    if (dynamic_cast<::Button*>(w) != nullptr || dynamic_cast<wxButton*>(w) != nullptr || dynamic_cast<::SideButton*>(w) != nullptr)
        return "button";
    if (dynamic_cast<wxRadioButton*>(w) != nullptr)
        return "radio";
    if (dynamic_cast<::ComboBox*>(w) != nullptr || dynamic_cast<wxComboBox*>(w) != nullptr)
        return "combo";
    if (dynamic_cast<wxChoice*>(w) != nullptr)
        return "choice";
    if (dynamic_cast<::SpinInput*>(w) != nullptr || dynamic_cast<wxSpinCtrl*>(w) != nullptr || dynamic_cast<wxSpinCtrlDouble*>(w) != nullptr)
        return "spin";
    if (dynamic_cast<::TextInput*>(w) != nullptr || dynamic_cast<wxTextCtrl*>(w) != nullptr)
        return "text";
    if (dynamic_cast<wxSlider*>(w) != nullptr)
        return "slider";
    if (dynamic_cast<wxListBox*>(w) != nullptr || dynamic_cast<wxDataViewCtrl*>(w) != nullptr || dynamic_cast<wxGrid*>(w) != nullptr ||
        dynamic_cast<wxListCtrl*>(w) != nullptr)
        return "list";
    if (dynamic_cast<wxBookCtrlBase*>(w) != nullptr)
        return "tabs";
    // Edge: a toolbar's buttons are items it draws, not windows; the walk lists them under it (toolbar_items()).
    if (dynamic_cast<wxAuiToolBar*>(w) != nullptr)
        return "toolbar";
    if (dynamic_cast<::RadioGroup*>(w) != nullptr || dynamic_cast<::TabCtrl*>(w) != nullptr)
        return "selector";
    if (dynamic_cast<wxStaticText*>(w) != nullptr)
        return "label";
    // Edge: the message of our message and error dialogs is a wxHtmlWindow; its text is its value.
    if (dynamic_cast<wxHtmlWindow*>(w) != nullptr)
        return "html";
    // Custom-drawn controls (the StaticBox family and the like) show a label but have no class of their own
    // here. Windows gives a window created without a label its name as its text, so a label that is the window's
    // own default name (a bare panel's "panel") is none.
    const wxString label = w->GetLabel();
    if (w->GetChildren().empty() && !label.empty() && !(label == w->GetName() && is_default_name(into_u8(label), w)))
        return "control";
    return {};
}

namespace {

wxTextEntry* text_entry(wxWindow* w)
{
    if (dynamic_cast<::ComboBox*>(w) != nullptr)
        return nullptr; // a TextInput too, but its value is the selection
    if (auto* ti = dynamic_cast<::TextInput*>(w))
        return ti->GetTextCtrl();
    return dynamic_cast<wxTextEntry*>(w);
}

// The window inside `w` that has the keyboard when `w` does: the text field of our inputs and of a combo box that is
// typed into, `w` itself for the rest.
wxWindow* focus_window(wxWindow* w)
{
    wxTextCtrl* inner = nullptr;
    if (auto* spin = dynamic_cast<::SpinInput*>(w))
        inner = spin->GetTextCtrl();
    else if (auto* input = dynamic_cast<::TextInput*>(w))
        inner = input->GetTextCtrl();
    return inner != nullptr && inner->IsShown() ? inner : w;
}

// Whether `w` has the keyboard. In agent test mode a field of ours has it when its text control does.
bool has_focus(wxWindow* w)
{
    const wxWindow* focused = wxWindow::FindFocus();
    return focused == w || (focused != nullptr && AgentTestMode::enabled() && focus_window(w) == focused);
}

// Edge (mcp gaps 21): where an open drop-down list is scrolled to, {offset, first_row, last_row, rows}, the rows it shows
// now (all of them, or those its filter leaves: `filter`, the text typed into it) counted from 0; empty for any other window,
// and outside agent test mode. A filter that leaves no row gives rows 0 and last_row -1.
json drop_down_place(const wxWindow* w)
{
    const auto* list = AgentTestMode::enabled() ? dynamic_cast<const ::DropDown*>(w) : nullptr;
    if (list == nullptr)
        return {};
    const ::DropDown::ScrollPlace place = list->GetScrollPlace();
    if (place.last < place.first && list->GetFilterText().empty())
        return {};
    json out{{"offset", place.offset}, {"first_row", place.first}, {"last_row", place.last}, {"rows", place.rows}};
    if (!list->GetFilterText().empty())
        out["filter"] = into_u8(list->GetFilterText());
    return out;
}

// A wxBookCtrlBase whose pages a person picks by their titles; a wxSimplebook shows none.
bool has_page_titles(const wxBookCtrlBase& book)
{
    if (dynamic_cast<const wxSimplebook*>(&book) != nullptr)
        return false;
    for (size_t i = 0; i < book.GetPageCount(); ++i)
        if (!book.GetPageText(i).empty())
            return true;
    return false;
}

} // namespace

namespace {
std::string row_label(wxWindow* w);
}

std::optional<SelectorChoices> selector_choices(wxWindow* w)
{
    SelectorChoices out;
    if (auto* group = dynamic_cast<::RadioGroup*>(w)) {
        // Its options' labels are its buttons, in order, each beside its radio icon.
        for (wxWindow* child : group->GetChildren())
            if (dynamic_cast<::Button*>(child) != nullptr) {
                wxString label = wxStripMenuCodes(child->GetLabel());
                label.Replace("\n", " ");
                out.options.push_back(into_u8(label));
            }
        out.selected = group->GetSelection();
    } else if (auto* tabs = dynamic_cast<::TabCtrl*>(w)) {
        for (unsigned int i = 0; i < tabs->GetCount(); ++i)
            out.options.push_back(into_u8(tabs->GetItemText(i)));
        out.selected = tabs->GetSelection();
        // The strip of a settings window has the numbers too, but does not show them.
        if (dynamic_cast<::TabWrap*>(w) != nullptr)
            for (unsigned int i = 0; i < tabs->GetCount(); ++i)
                out.changes.push_back(tabs->GetItemChanges(i));
    } else if (auto* book = dynamic_cast<wxBookCtrlBase*>(w); book != nullptr && has_page_titles(*book)) {
        for (size_t i = 0; i < book->GetPageCount(); ++i)
            out.options.push_back(into_u8(book->GetPageText(i)));
        out.selected = book->GetSelection();
    } else
        return std::nullopt;
    return out;
}

std::string selector_note(const SelectorChoices& choices)
{
    std::string options, changed;
    for (std::size_t i = 0; i < choices.options.size(); ++i) {
        options += (i == 0 ? "" : " | ") + choices.options[i];
        if (i < choices.changes.size() && choices.changes[i] > 0)
            changed += (changed.empty() ? "" : " | ") + choices.options[i] + " " + std::to_string(choices.changes[i]);
    }
    return "options: " + options + (changed.empty() ? "" : "; changed settings: " + changed);
}

bool secret_by_name(const std::string& label, const std::string& option)
{
    const std::string text = inspector_lower(label + " " + option);
    for (const char* word : {"password", "passcode", "access code", "access_code", "api key", "apikey", "api_key", "token", "secret",
                             "serial number"})
        if (text.find(word) != std::string::npos)
            return true;
    return false;
}

bool secret_input(const std::string& kind, const std::string& name, const std::string& label)
{
    return kind == "input_secret" || (kind.rfind("input", 0) == 0 && secret_by_name(name, label));
}

bool holds_secret(wxWindow* w)
{
    if (w == nullptr)
        return false;
    // The style bit means a password only on a text control; other classes use the same bit for other things.
    auto secret = [](wxWindow* x) {
        return x->GetName() == kSecretField || (dynamic_cast<wxTextCtrl*>(x) != nullptr && x->HasFlag(wxTE_PASSWORD));
    };
    if (secret(w))
        return true;
    if (auto* ti = dynamic_cast<::TextInput*>(w); ti != nullptr && ti->GetTextCtrl() != nullptr && secret(ti->GetTextCtrl()))
        return true;
    // Edge: most of our fields for access codes, API keys and tokens are plain text inputs, so a text field is
    // also judged by what it is called.
    if (text_entry(w) == nullptr)
        return false;
    wxString tip = w->GetToolTipText().BeforeFirst(wxUniChar(10));
    return secret_by_name(row_label(w) + " " + into_u8(w->GetLabel()) + " " + into_u8(tip), option_key_of(w));
}

std::string value_of(wxWindow* w)
{
    if (auto* web = dynamic_cast<wxWebView*>(w))
        return without_query(into_u8(web->GetCurrentURL()));
    if (auto* html = dynamic_cast<wxHtmlWindow*>(w)) {
        // The shown text, without its markup; a long page is cut.
        static constexpr std::size_t kMaxHtmlText = 4000;
        wxString text = html->ToText();
        std::string out = into_u8(text.Trim().Trim(false));
        if (out.size() > kMaxHtmlText) {
            std::size_t cut = kMaxHtmlText;
            while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80)
                --cut; // not inside a UTF-8 sequence
            out.erase(cut);
            out += " ...";
        }
        return out;
    }
    if (auto* spin = dynamic_cast<::SpinInput*>(w))
        return std::to_string(spin->GetValue());
    if (auto* spin = dynamic_cast<wxSpinCtrl*>(w))
        return std::to_string(spin->GetValue());
    if (auto* spin = dynamic_cast<wxSpinCtrlDouble*>(w))
        return std::to_string(spin->GetValue());
    if (auto* slider = dynamic_cast<wxSlider*>(w))
        return std::to_string(slider->GetValue());
    if (auto* items = dynamic_cast<wxItemContainer*>(w); items != nullptr && dynamic_cast<wxListBox*>(w) == nullptr) {
        const int sel = items->GetSelection();
        if (sel != wxNOT_FOUND)
            return into_u8(items->GetString(unsigned(sel)));
    }
    if (const std::optional<SelectorChoices> choices = selector_choices(w);
        choices && choices->selected >= 0 && choices->selected < int(choices->options.size()) && dynamic_cast<wxBookCtrlBase*>(w) == nullptr)
        return choices->options[std::size_t(choices->selected)];
    if (holds_secret(w))
        return {};
    if (wxTextEntry* te = text_entry(w)) {
        const std::string text = into_u8(te->GetValue());
        // A read-only field that hides its text control and draws its label in its place (a tagged spool's filament).
        auto* field = dynamic_cast<::TextInput*>(w);
        if (text.empty() && field != nullptr && !field->GetTextCtrl()->IsShown() && !te->IsEditable())
            return into_u8(field->GetLabel());
        return text;
    }
    return {};
}

int checked_of(wxWindow* w)
{
    if (auto* c = dynamic_cast<wxCheckBox*>(w)) {
        if (c->Is3State() && c->Get3StateValue() == wxCHK_UNDETERMINED)
            return 2;
        return c->GetValue() ? 1 : 0;
    }
    if (auto* t = dynamic_cast<wxBitmapToggleButton*>(w)) // CheckBox and SwitchButton too
        return t->GetValue() ? 1 : 0;
    if (auto* t = dynamic_cast<wxToggleButton*>(w))
        return t->GetValue() ? 1 : 0;
    if (auto* r = dynamic_cast<wxRadioButton*>(w))
        return r->GetValue() ? 1 : 0;
    return -1;
}

namespace {

// What a preset list keeps in place of data for a row that is no preset: a heading, a preset that does not fit the printer,
// a row that starts the setup wizard. LABEL_ITEM_MAX for any other row.
PresetComboBox::LabelItemType row_marker(const PresetComboBox& list, unsigned row)
{
    const auto marker = reinterpret_cast<std::size_t>(list.GetClientData(row));
    return marker >= std::size_t(PresetComboBox::LABEL_ITEM_DISABLED) && marker < std::size_t(PresetComboBox::LABEL_ITEM_MAX) ?
               PresetComboBox::LabelItemType(marker) :
               PresetComboBox::LABEL_ITEM_MAX;
}

} // namespace

std::optional<Choices> choices_of(wxWindow* w)
{
    auto* items = dynamic_cast<wxItemContainer*>(w);
    if (items == nullptr)
        return std::nullopt;
    Choices        out;
    auto*          ours   = dynamic_cast<::ComboBox*>(w);
    auto*          preset = dynamic_cast<PresetComboBox*>(w);
    const unsigned count  = items->GetCount();
    out.labels.reserve(count);
    out.blocked.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
        out.labels.push_back(into_u8(items->GetString(i)));
        bool blocked = ours != nullptr && ours->IsItemDisabled(i);
        // A preset list's headings, and its rows that start the setup wizard, carry a marker in place of data.
        blocked = blocked || (preset != nullptr && row_marker(*preset, i) != PresetComboBox::LABEL_ITEM_MAX);
        out.blocked.push_back(blocked);
    }
    auto* box = dynamic_cast<wxListBox*>(w);
    out.selected = box != nullptr && box->HasMultipleSelection() ? -1 : items->GetSelection();
    return out;
}

namespace {

// The text left of a control on its row: how the forms label their fields.
std::string row_label(wxWindow* w)
{
    wxWindow* parent = w->GetParent();
    if (parent == nullptr)
        return {};
    const wxRect r  = w->GetRect();
    const int    cy = r.y + r.height / 2;
    wxWindow*    best    = nullptr;
    int          best_dx = INT_MAX;
    for (wxWindow* sib : parent->GetChildren()) {
        if (sib == w || !sib->IsShown() || sib->GetLabel().Trim().empty())
            continue;
        if (dynamic_cast<wxStaticText*>(sib) == nullptr && kind_of(sib) != "control")
            continue;
        const wxRect s = sib->GetRect();
        if (s.GetRight() > r.x || cy < s.y || cy > s.GetBottom())
            continue;
        if (r.x - s.GetRight() < best_dx) {
            best_dx = r.x - s.GetRight();
            best    = sib;
        }
    }
    if (best == nullptr)
        return {};
    wxString label = best->GetLabel();
    label.Replace("\n", " ");
    return into_u8(label.Trim().Trim(false));
}

} // namespace

std::string option_label(const std::string& key)
{
    const ConfigOptionDef* def = print_config_def.get(key.substr(0, key.find('[')));
    return def == nullptr || def->label.empty() ? std::string() : into_u8(_(def->label));
}

std::string label_of(wxWindow* w)
{
    // A popup has no title, and a drop-down list's tooltip is the hovered item's.
    if (dynamic_cast<wxPopupWindow*>(w) != nullptr)
        return {};
    if (auto* tlw = dynamic_cast<wxTopLevelWindow*>(w))
        return into_u8(tlw->GetTitle());
    // Input fields are named by the setting they edit or the label on their row; their own label is a unit ("mm")
    // or nothing.
    const std::string kind = kind_of(w);
    if (kind == "text" || kind == "spin" || kind == "combo" || kind == "choice" || kind == "slider" || kind == "toggle" || kind == "switch" ||
        kind == "selector" || ((kind == "checkbox" || kind == "radio") && w->GetLabel().Trim().empty())) {
        if (const std::string key = option_key_of(w); !key.empty())
            if (std::string l = option_label(key); !l.empty())
                return l;
        if (std::string l = row_label(w); !l.empty())
            return l;
    }
    wxString label = w->GetLabel();
    if (label.Trim().Trim(false).empty() && dynamic_cast<wxStaticText*>(w) == nullptr) {
        // Icon buttons say what they do in their tooltip.
        label = w->GetToolTipText().BeforeFirst('\n');
        if (label.StartsWith(_L("parameter name") + ": "))
            label.clear();
    }
    label.Replace("\n", " ");
    // Windows gives a window created without a label its name as its text: a bare panel's "panel" is no label.
    if (label == w->GetName() && is_default_name(into_u8(label), w))
        return {};
    return into_u8(wxStripMenuCodes(label));
}

// The setting fields have a "parameter name: <option key>" line in their tooltip.
std::string option_key_of(wxWindow* w)
{
    auto from_tooltip = [](wxWindow* x) -> std::string {
        const wxString prefix = _L("parameter name") + ": ";
        for (const wxString& line : wxSplit(x->GetToolTipText(), '\n', '\0')) {
            if (!line.StartsWith(prefix))
                continue;
            const std::string key = into_u8(line.Mid(prefix.length()).Trim());
            const bool ok = !key.empty() && std::all_of(key.begin(), key.end(), [](unsigned char c) {
                return Slic3r::is_ascii_alnum(c) || c == '_' || c == '[' || c == ']';
            });
            return ok ? key : std::string();
        }
        return {};
    };
    if (std::string key = from_tooltip(w); !key.empty())
        return key;
    // TextInput and SpinInput put the tooltip on their inner text control.
    if (dynamic_cast<::TextInput*>(w) != nullptr || dynamic_cast<::SpinInput*>(w) != nullptr)
        for (wxWindow* child : w->GetChildren())
            if (std::string key = from_tooltip(child); !key.empty())
                return key;
    return {};
}

std::string meaningful_name(wxWindow* w)
{
    const std::string name = into_u8(w->GetName());
    return is_default_name(name, w) ? std::string() : name;
}

namespace {

wxPoint client_pos_in_tlw(wxWindow* w)
{
    wxWindow* tlw = wxGetTopLevelParent(w);
    if (tlw == nullptr || tlw == w)
        return {0, 0};
    return w->ClientToScreen(wxPoint(0, 0)) - tlw->ClientToScreen(wxPoint(0, 0));
}

// Shown top-level windows: the main frame first, then the others (modal dialogs last, in the order they opened).
std::vector<wxTopLevelWindow*> top_level_windows(ModalTracker& modals)
{
    std::vector<wxTopLevelWindow*> out;
    if (wxGetApp().mainframe != nullptr && wxGetApp().mainframe->IsShown())
        out.push_back(wxGetApp().mainframe);
    const std::vector<wxDialog*> stack = modals.stack();
    for (wxWindow* w : wxTopLevelWindows) {
        auto* tlw = dynamic_cast<wxTopLevelWindow*>(w);
        if (tlw == nullptr || !tlw->IsShown() || tlw == wxGetApp().mainframe || tlw->GetName() == kHiddenFromAutomation)
            continue;
        if (std::find(stack.begin(), stack.end(), tlw) != stack.end())
            continue;
        out.push_back(tlw);
    }
    for (wxDialog* d : stack)
        if (d->IsShown())
            out.push_back(d);
    return out;
}

// A menu item's label as automation names it: without mnemonic and without the key shown after it, so a menu
// path is the same on every platform.
std::string menu_label(const wxMenuItem& item) { return into_u8(item.GetItemLabelText()); }

// The menu `menu` is a submenu of, at any depth, or `menu` itself.
wxMenu& menu_root(wxMenu& menu)
{
    wxMenu* root = &menu;
    while (root->GetParent() != nullptr)
        root = root->GetParent();
    return *root;
}

// Whether automation lists a menu item. macOS: not the application menu's own system items (Services, Hide, Hide
// Others, Show All: they act on other programs too, which nothing here may do), its Quit (app_quit ends a copy), nor
// wx's placeholders for About and Preferences, which it hides because the app adds its own items for them.
bool listed_menu_item(const wxMenuItem& item)
{
#ifdef __WXOSX__
    const int id = item.GetId();
    if ((id >= wxID_OSX_MENU_FIRST && id <= wxID_OSX_MENU_LAST) || id == wxApp::s_macExitMenuItemId ||
        id == wxApp::s_macAboutMenuItemId || id == wxApp::s_macPreferencesMenuItemId)
        return false;
#else
    (void) item;
#endif
    return true;
}

// A menu path's next step: "File>Export"; an item of a menu without a name of its own is named alone.
std::string menu_path(const std::string& prefix, const std::string& label) { return prefix.empty() ? label : prefix + ">" + label; }

// The menus of the main window: its menu bar on macOS; elsewhere the title bar's File menu, its dropdown menu
// and its Calibration menu. Edge: the dropdown holds items of its own beside its submenus (Preferences, Themes,
// Costs), so it is listed whole under no name: "Edit>Undo", "Preferences".
std::vector<std::pair<std::string, wxMenu*>> main_menus()
{
    std::vector<std::pair<std::string, wxMenu*>> out;
    MainFrame* frame = wxGetApp().mainframe;
    if (frame == nullptr)
        return out;
    if (wxMenuBar* bar = frame->GetMenuBar(); bar != nullptr) {
#ifdef __WXOSX__
        // The application menu (About, Preferences, Themes...), which macOS draws apart from the menu bar's own.
        if (wxMenu* apple = bar->OSXGetAppleMenu(); apple != nullptr)
            out.emplace_back(into_u8(wxTheApp->GetAppDisplayName()), apple);
#endif
        for (size_t i = 0; i < bar->GetMenuCount(); ++i)
            out.emplace_back(into_u8(wxStripMenuCodes(bar->GetMenuLabel(i))), bar->GetMenu(i));
        return out;
    }
    if (BBLTopbar* topbar = frame->topbar()) {
        wxMenu* top  = topbar->GetTopMenu();
        wxMenu* file = topbar->GetFileMenu();
        if (file != nullptr && &menu_root(*file) != top)
            out.emplace_back(into_u8(_L("File")), file);
        if (top != nullptr)
            out.emplace_back(std::string(), top);
        if (wxMenu* calib = topbar->GetCalibMenu(); calib != nullptr && calib->GetMenuItemCount() > 0)
            out.emplace_back(into_u8(_L("Calibration")), calib);
    }
    return out;
}

// Finds a menu item by id under the main menus, with its label path.
wxMenuItem* find_menu_item(int id, std::string* path)
{
    std::function<wxMenuItem*(wxMenu*, const std::string&)> search = [&](wxMenu* menu, const std::string& prefix) -> wxMenuItem* {
        for (wxMenuItem* item : menu->GetMenuItems()) {
            if (item->IsSeparator() || !listed_menu_item(*item))
                continue;
            const std::string here = menu_path(prefix, menu_label(*item));
            if (item->GetId() == id && !item->IsSubMenu()) {
                if (path)
                    *path = here;
                return item;
            }
            if (item->IsSubMenu())
                if (wxMenuItem* found = search(item->GetSubMenu(), here))
                    return found;
        }
        return nullptr;
    };
    for (const auto& [label, menu] : main_menus())
        if (wxMenuItem* found = search(menu, label))
            return found;
    return nullptr;
}

} // namespace

// ---- popups and rows of lists -----------------------------------------------------------------

wxWindow* owning_window(wxWindow* w)
{
    wxWindow* top = w != nullptr ? wxGetTopLevelParent(w) : nullptr;
    while (dynamic_cast<wxPopupWindow*>(top) != nullptr && top->GetParent() != nullptr)
        top = wxGetTopLevelParent(top->GetParent());
    return top;
}

bool skipped_by_walks(const wxWindow* w) { return w->GetName() == kHiddenFromAutomation; }

bool hidden_from_automation(const wxWindow* w)
{
    for (const wxWindow* at = w; at != nullptr; at = at->GetParent()) {
        if (at->GetName() == kHiddenFromAutomation)
            return true;
        // A popup belongs to the window that opened it; any other top-level window ends the chain.
        if (at->IsTopLevel() && dynamic_cast<const wxPopupWindow*>(at) == nullptr)
            return false;
    }
    return false;
}

std::string within_of(wxWindow* w)
{
    wxWindow* top = owning_window(w);
    return top != nullptr && top != wxGetApp().mainframe ? label_of(top) : std::string();
}

std::vector<wxWindow*> popups_of(wxWindow* top)
{
    std::vector<wxWindow*> out;
    std::function<void(wxWindow*)> visit = [&](wxWindow* w) {
        for (wxWindow* child : w->GetChildren()) {
            if (dynamic_cast<wxTopLevelWindow*>(child) != nullptr || !child->IsShown() || skipped_by_walks(child))
                continue;
            if (dynamic_cast<wxPopupWindow*>(child) != nullptr)
                out.push_back(child);
            visit(child);
        }
    };
    if (top != nullptr)
        visit(top);
    return out;
}

// ---- what a person can see --------------------------------------------------------------------

namespace {

UiRect ui_rect(const wxRect& r) { return {r.x, r.y, r.width, r.height}; }

// A top-level window or a popup: it is placed on the screen, not inside the window above it.
bool ends_clipping(wxWindow* w) { return w->IsTopLevel() || dynamic_cast<wxPopupWindow*>(w) != nullptr; }

// The window's scrolling, when it is the one whose content its scrolling moves.
wxScrollHelperBase* scroller_of(wxWindow* w)
{
    auto* scroller = dynamic_cast<wxScrollHelperBase*>(w);
    if (scroller != nullptr)
        return scroller->GetTargetWindow() == w ? scroller : nullptr;
    // Our own ScrolledWindow scrolls a panel two levels down.
    wxWindow* above = w != nullptr ? w->GetParent() : nullptr;
    for (int i = 0; i < 2 && above != nullptr; ++i, above = above->GetParent())
        if (auto* ours = dynamic_cast<::ScrolledWindow*>(above))
            return ours->GetTargetWindow() == w ? ours : nullptr;
    return nullptr;
}

} // namespace

Shown shown_in(wxWindow* parent, const wxRect& on_screen)
{
    std::vector<ClipStep> above;
    for (wxWindow* p = parent; p != nullptr; p = p->GetParent()) {
        if (ends_clipping(p)) {
            // A minimized window's placement says nothing about what it shows once it is back.
            auto* tlw = dynamic_cast<wxTopLevelWindow*>(p);
            if (tlw == nullptr || !tlw->IsIconized())
                above.push_back({ui_rect(p->GetScreenRect()), false, false});
            break;
        }
        ClipStep step;
        step.client = ui_rect(wxRect(p->ClientToScreen(wxPoint(0, 0)), p->GetClientSize()));
        if (wxScrollHelperBase* scroller = scroller_of(p)) {
            int unit_x = 0, unit_y = 0;
            scroller->GetScrollPixelsPerUnit(&unit_x, &unit_y);
            step.scrolls_x = unit_x > 0;
            step.scrolls_y = unit_y > 0;
        }
        above.push_back(step);
    }
    return shown_within(ui_rect(on_screen), above);
}

Shown shown_of(wxWindow* w)
{
    if (w == nullptr)
        return Shown::OffScreen;
    if (ends_clipping(w)) // a window or a popup: nothing above it clips it
        return Shown::Visible;
    return shown_in(w->GetParent(), w->GetScreenRect());
}

std::string region_name(const AgentRegion& region)
{
    // A row by its index too: a preset is listed twice (as a favourite and below), and typing a filter moves the rows.
    return std::string(region.kind) + ":" + (region.item < 0 ? std::string() : "#" + std::to_string(region.item) + ":") +
           (region.option.empty() ? std::string() : region.option + ":") + into_u8(region.label);
}

std::vector<AgentRegion> drop_down_regions(const ::DropDown& list)
{
    const std::vector<::DropDown::ListedRow> rows = list.GetListedRows();
    // The stars are the favourites' only in a preset list, which can say which preset a row stands for.
    auto* const               presets = dynamic_cast<PresetComboBox*>(list.GetParent());
    FavoriteFilamentsUI::Kind kind    = FavoriteFilamentsUI::Kind::Filament;
    std::set<std::string>     favorites;
    const bool                known   = presets != nullptr && FavoriteFilamentsUI::kind_of(presets->get_type(), kind);
    if (known)
        favorites = FavoriteFilamentsUI::load(kind);
    const bool stars = std::any_of(rows.begin(), rows.end(), [](const ::DropDown::ListedRow& r) { return !r.action.IsEmpty(); });

    std::vector<AgentRegion> out;
    out.reserve(stars ? rows.size() * 2 : rows.size());
    const auto middle = [](const wxRect& r, bool in_view) { return wxPoint(r.x + r.width / 2, in_view ? r.y + r.height / 2 : -1); };
    for (const ::DropDown::ListedRow& r : rows) {
        const PresetComboBox::LabelItemType marker = presets != nullptr ? row_marker(*presets, unsigned(r.item)) : PresetComboBox::LABEL_ITEM_MAX;
        const bool grey = list.IsItemDisabled(r.item);
        AgentRegion row;
        row.kind  = "row";
        row.label = list.GetItemText(r.item);
        row.label.Replace("\n", " ");
        row.item  = r.item;
        row.rect  = r.rect;
        row.at    = middle(wxRect(r.rect.x, r.rect.y, r.action.IsEmpty() ? r.rect.width : r.action.x - r.rect.x, r.rect.height), r.in_view);
        if (r.item == list.GetSelection())
            row.checked = 1;
        switch (marker) {
        case PresetComboBox::LABEL_ITEM_MARKER:
        case PresetComboBox::LABEL_ITEM_PHYSICAL_PRINTERS: row.kind = "heading"; break;
        case PresetComboBox::LABEL_ITEM_DISABLED: row.enabled = false; break;
        case PresetComboBox::LABEL_ITEM_MAX:
            // Of a list with a star on each preset, the grey rows without one are its groups' titles.
            if (grey && stars && r.action.IsEmpty())
                row.kind = "heading";
            else
                row.enabled = !grey;
            break;
        default: row.no_click = "That row starts the setup wizard: widget_click does not open it, as widget_set does not"; break;
        }
        if (std::string(row.kind) == "heading")
            row.no_click = "A heading of the list picks nothing";
        else if (!row.enabled)
            row.no_click = "That row is disabled: a click on it picks nothing";
        const wxString label = row.label;
        out.push_back(std::move(row));
        if (r.action.IsEmpty())
            continue;
        AgentRegion star;
        star.kind  = "favorite_star";
        star.label = label;
        star.item  = r.item;
        star.rect  = r.action;
        star.at    = middle(r.action, r.in_view);
        if (known)
            star.checked = favorites.count(presets->favorite_key_of_row(unsigned(r.item))) > 0 ? 1 : 0;
        out.push_back(std::move(star));
    }
    return out;
}

bool scroll_into_view(wxWindow* w) { return w != nullptr && scroll_into_view(w, wxRect(w->ScreenToClient(w->GetScreenPosition()), w->GetSize())); }

bool scroll_into_view(wxWindow* w, const wxRect& part)
{
    bool moved = false;
    for (wxWindow* p = w != nullptr ? w->GetParent() : nullptr; p != nullptr && !ends_clipping(p); p = p->GetParent()) {
        wxScrollHelperBase* scroller = scroller_of(p);
        if (scroller == nullptr)
            continue;
        int unit_x = 0, unit_y = 0;
        scroller->GetScrollPixelsPerUnit(&unit_x, &unit_y);
        // Where the control is now: an inner panel scrolled a moment ago has moved it.
        const wxPoint pos  = w->ClientToScreen(part.GetPosition()) - p->ClientToScreen(wxPoint(0, 0));
        const wxSize  size = part.GetSize(), client = p->GetClientSize();
        const int     dx   = scroll_units(scroll_delta(pos.x, size.x, client.x), unit_x);
        const int     dy   = scroll_units(scroll_delta(pos.y, size.y, client.y), unit_y);
        if (dx == 0 && dy == 0)
            continue;
        const wxPoint start = scroller->GetViewStart();
        // The panel's own scrolling, as its scroll bar does it: -1 leaves an axis where it is.
        scroller->Scroll(dx != 0 ? std::max(0, start.x + dx) : -1, dy != 0 ? std::max(0, start.y + dy) : -1);
        moved = true;
    }
    return moved;
}

std::vector<ToolbarItem> toolbar_items(wxAuiToolBar& bar)
{
    // The buttons without a label that wx has an id for.
    static const std::map<int, std::string> standard{{wxID_OPEN, "open"},
                                                     {wxID_SAVE, "save"},
                                                     {wxID_UNDO, "undo"},
                                                     {wxID_REDO, "redo"},
                                                     {wxID_ICONIZE_FRAME, "minimize"},
                                                     {wxID_MAXIMIZE_FRAME, "maximize"},
                                                     {wxID_CLOSE_FRAME, "close"}};
    std::vector<ToolbarItem> out;
    for (size_t i = 0; i < bar.GetToolCount(); ++i) {
        wxAuiToolBarItem* item = bar.FindToolByIndex(int(i));
        if (item == nullptr)
            continue;
        // Buttons only: a separator, a spacer and a label are nothing to press, and a control is a window of its own.
        const int kind = item->GetKind();
        if (kind != wxITEM_NORMAL && kind != wxITEM_CHECK && kind != wxITEM_RADIO)
            continue;
        ToolbarItem t;
        // A bar that is laid out says where each button is; one it gives no room (hidden, or parked away) is not listed.
        if (wxSizerItem* placed = item->GetSizerItem()) {
            const wxRect r = placed->GetRect();
            if (!placed->IsShown() || r.width <= 0 || r.height <= 0)
                continue;
            t.x = r.x, t.y = r.y, t.w = r.width, t.h = r.height;
        }
        t.id      = item->GetId();
        t.label   = into_u8(item->GetLabel());
        t.tip     = into_u8(item->GetShortHelp());
        t.enabled = (item->GetState() & wxAUI_BUTTON_STATE_DISABLED) == 0;
        if (kind != wxITEM_NORMAL)
            t.checked = (item->GetState() & wxAUI_BUTTON_STATE_CHECKED) != 0 ? 1 : 0;
        if (t.label.empty()) {
            const auto known = standard.find(t.id);
            t.name           = known != standard.end() ? known->second : "tool" + std::to_string(t.id);
        }
        out.push_back(std::move(t));
    }
    return out;
}

namespace {

std::string joined(const std::vector<std::string>& parts, const char* separator)
{
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i)
        out += (i == 0 ? "" : separator) + parts[i];
    return out;
}

// The object list's columns by model column (ColumnNumber): it shows no header, so they are named here.
const char* const kObjectListColumns[] = {"Name", "Printable", "Visibility", "Filament", "Support", "Color", "Sinking", "Editing"};

std::vector<wxDataViewColumn*> shown_columns(wxDataViewCtrl& ctrl)
{
    std::vector<wxDataViewColumn*> out;
    for (unsigned i = 0; i < ctrl.GetColumnCount(); ++i)
        if (wxDataViewColumn* c = ctrl.GetColumn(i); c != nullptr && !c->IsHidden())
            out.push_back(c);
    return out;
}

std::string column_name(wxDataViewCtrl& ctrl, const wxDataViewColumn& col, std::size_t pos)
{
    if (dynamic_cast<ObjectList*>(&ctrl) != nullptr && col.GetModelColumn() < std::size(kObjectListColumns))
        return kObjectListColumns[col.GetModelColumn()];
    wxString title = col.GetTitle();
    const std::string name = into_u8(title.Trim().Trim(false));
    return name.empty() ? "#" + std::to_string(pos + 1) : name;
}

// A cell's text as it shows: outside macOS some trees draw theirs from markup (<b>, <span color="...">), whose
// tags and entities are not shown. Other text is kept as it is.
std::string shown_text(const wxString& value)
{
    const std::string text = into_u8(value);
    if (text.empty() || text.front() != '<')
        return text;
    static constexpr std::pair<std::string_view, char> entities[] = {{"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}, {"&quot;", '"'}, {"&apos;", '\''}};
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '<') {
            if ((i = text.find('>', i)) == std::string::npos)
                return text;
            continue;
        }
        char c = text[i];
        if (c == '&')
            for (const auto& [entity, plain] : entities)
                if (text.compare(i, entity.size(), entity) == 0) {
                    c = plain;
                    i += entity.size() - 1;
                    break;
                }
        out += c;
    }
    return out;
}

// The text a data view cell shows, or for a checkbox cell nothing, its state going to `checked` (the row's
// first). Icon cells show nothing.
std::optional<std::string> cell_text(wxDataViewModel& model, const wxDataViewItem& item, unsigned col, int& checked)
{
    wxVariant v;
    model.GetValue(v, item, col);
    const wxString type = v.GetType();
    if (type == "bool") {
        if (checked < 0)
            checked = v.GetBool() ? 1 : 0;
        return std::nullopt;
    }
    if (type == "string")
        return shown_text(v.GetString());
    if (type == "wxDataViewIconText") {
        wxDataViewIconText text;
        text << v;
        return shown_text(text.GetText());
    }
    if (type == "DataViewBitmapText") {
        DataViewBitmapText text;
        text << v;
        return shown_text(text.GetText());
    }
    if (type == "long" || type == "double")
        return into_u8(v.MakeString());
    return std::nullopt;
}

void data_view_rows(wxDataViewCtrl& ctrl, std::vector<ListRow>& out, std::size_t limit)
{
    wxDataViewModel* model = ctrl.GetModel();
    if (model == nullptr)
        return;
    const std::vector<wxDataViewColumn*> cols = shown_columns(ctrl);
    // Expanded branches only: a row a person does not see is not listed. (Upstream lists collapsed ones too, for
    // the actions that expand them; those come with the input slice.)
    std::function<void(const wxDataViewItem&, const std::vector<std::string>&, int)> add =
        [&](const wxDataViewItem& parent, const std::vector<std::string>& above, int depth) {
            wxDataViewItemArray children;
            model->GetChildren(parent, children);
            for (const wxDataViewItem& item : children) {
                if (out.size() >= limit)
                    return;
                ListRow row;
                row.path = above;
                bool labelled = false;
                for (wxDataViewColumn* col : cols) {
                    const std::optional<std::string> text = cell_text(*model, item, col->GetModelColumn(), row.checked);
                    if (!text)
                        continue;
                    if (!labelled)
                        row.path.push_back(*text);
                    else if (!text->empty())
                        row.value += (row.value.empty() ? "" : " | ") + *text;
                    labelled = true;
                }
                if (!labelled)
                    row.path.emplace_back();
                row.selected = ctrl.IsSelected(item);
                row.depth    = depth;
                row.item     = item;
                const std::vector<std::string> path = row.path;
                out.push_back(std::move(row));
                if (model->IsContainer(item) && ctrl.IsExpanded(item))
                    add(item, path, depth + 1);
            }
        };
    add(wxDataViewItem(nullptr), {}, 0);
}

void list_box_rows(wxListBox& box, std::vector<ListRow>& out, std::size_t limit)
{
    auto* checks = dynamic_cast<wxCheckListBox*>(&box);
    for (unsigned i = 0; i < box.GetCount() && out.size() < limit; ++i) {
        ListRow row;
        row.path     = {into_u8(box.GetString(i))};
        row.checked  = checks == nullptr ? -1 : checks->IsChecked(i) ? 1 : 0;
        row.selected = box.IsSelected(int(i));
        row.index    = int(i);
        out.push_back(std::move(row));
    }
}

// A table's column titles as its header shows them, without a sort indicator; empty for a hidden or untitled
// column. A table that hides its column labels draws its titles as its first row, so they are read from there.
std::vector<std::string> grid_titles(wxGrid& grid)
{
    const bool               header_row = grid.GetColLabelSize() == 0;
    std::vector<std::string> out(std::size_t(std::max(grid.GetNumberCols(), 0)));
    for (int c = 0; c < int(out.size()); ++c) {
        if (!grid.IsColShown(c) || (header_row && grid.GetNumberRows() == 0))
            continue;
        wxString title = header_row ? grid.GetCellValue(0, c) : grid.GetColLabelValue(c);
        title.Trim();
        while (title.EndsWith(wxString::FromUTF8("\xE2\x86\x91")) || title.EndsWith(wxString::FromUTF8("\xE2\x86\x93")))
            title.RemoveLast().Trim();
        out[std::size_t(c)] = into_u8(title);
    }
    return out;
}

// A cell's text without the indent a table may draw parts with; a checkbox cell's state.
std::string grid_cell(wxGrid& grid, int row, int col)
{
    wxGridTableBase* table = grid.GetTable();
    if (table->GetTypeName(row, col) == wxGRID_VALUE_BOOL && table->CanGetValueAs(row, col, wxGRID_VALUE_BOOL))
        return table->GetValueAsBool(row, col) ? "yes" : "no";
    wxString text = grid.GetCellValue(row, col);
    return into_u8(text.Trim().Trim(false));
}

// The column a table row is named by: its "Name" column, else its first titled one.
int grid_name_column(const std::vector<std::string>& titles)
{
    const auto name = std::find(titles.begin(), titles.end(), "Name");
    if (name != titles.end())
        return int(name - titles.begin());
    const auto titled = std::find_if(titles.begin(), titles.end(), [](const std::string& t) { return !t.empty(); });
    return titled == titles.end() ? -1 : int(titled - titles.begin());
}

// A table's rows: named by their "Name" cell, else by their row label where the table shows one, else by their
// first titled cell, with every titled cell as the value.
void grid_rows(wxGrid& grid, std::vector<ListRow>& out, std::size_t limit)
{
    if (grid.GetTable() == nullptr)
        return;
    const std::vector<std::string> titles = grid_titles(grid);
    const bool                     named  = std::find(titles.begin(), titles.end(), "Name") != titles.end();
    const int                      name   = grid_name_column(titles);
    for (int r = grid.GetColLabelSize() == 0 ? 1 : 0; r < grid.GetNumberRows() && out.size() < limit; ++r) {
        if (!grid.IsRowShown(r))
            continue;
        ListRow                  row;
        std::vector<std::string> cells;
        for (int c = 0; c < int(titles.size()); ++c)
            if (!titles[std::size_t(c)].empty())
                cells.push_back(grid_cell(grid, r, c));
        row.path     = {!named && grid.GetRowLabelSize() > 0 ? into_u8(grid.GetRowLabelValue(r)) : name >= 0 ? grid_cell(grid, r, name) : std::string()};
        row.value    = joined(cells, " | ");
        row.selected = grid.GetGridCursorRow() == r;
        row.index    = r;
        out.push_back(std::move(row));
    }
}

// A report list's column titles, "#n" for an untitled one; nothing for the other list modes, whose items have
// only their text.
std::vector<std::string> list_ctrl_columns(wxListCtrl& list)
{
    std::vector<std::string> out;
    if (!list.InReportView())
        return out;
    for (int c = 0; c < list.GetColumnCount(); ++c) {
        wxListItem column;
        column.SetMask(wxLIST_MASK_TEXT);
        list.GetColumn(c, column);
        wxString title = column.GetText();
        title.Trim().Trim(false);
        out.push_back(title.empty() ? "#" + std::to_string(c + 1) : into_u8(title));
    }
    return out;
}

// A list control's items: named by their first column, with the other columns as the value.
void list_ctrl_rows(wxListCtrl& list, std::vector<ListRow>& out, std::size_t limit)
{
    const int columns = list.InReportView() ? list.GetColumnCount() : 1;
    for (long i = 0; i < list.GetItemCount() && out.size() < limit; ++i) {
        ListRow                  row;
        std::vector<std::string> cells;
        for (int c = 1; c < columns; ++c)
            cells.push_back(into_u8(list.GetItemText(i, c)));
        row.path     = {into_u8(list.GetItemText(i, 0))};
        row.value    = joined(cells, " | ");
        row.selected = list.GetItemState(i, wxLIST_STATE_SELECTED) != 0;
        row.index    = int(i);
        out.push_back(std::move(row));
    }
}

std::optional<ListRow> find_row(wxWindow& list, const std::vector<std::string>& path, int twin)
{
    for (ListRow& row : list_rows(&list))
        if (row.path == path && row.twin == twin)
            return std::move(row);
    return std::nullopt;
}

} // namespace

std::vector<ListRow> list_rows(wxWindow* list, std::size_t limit)
{
    std::vector<ListRow> out;
    if (auto* view = dynamic_cast<wxDataViewCtrl*>(list))
        data_view_rows(*view, out, limit);
    else if (auto* box = dynamic_cast<wxListBox*>(list))
        list_box_rows(*box, out, limit);
    else if (auto* grid = dynamic_cast<wxGrid*>(list))
        grid_rows(*grid, out, limit);
    else if (auto* items = dynamic_cast<wxListCtrl*>(list))
        list_ctrl_rows(*items, out, limit);
    // Rows with the same labels are told apart by their order.
    std::map<std::vector<std::string>, int> seen;
    for (ListRow& row : out)
        row.twin = seen[row.path]++;
    return out;
}

bool is_row_list(wxWindow* w)
{
    return dynamic_cast<wxDataViewCtrl*>(w) != nullptr || dynamic_cast<wxListBox*>(w) != nullptr || dynamic_cast<wxGrid*>(w) != nullptr ||
           dynamic_cast<wxListCtrl*>(w) != nullptr;
}

std::vector<std::string> list_columns(wxWindow* list)
{
    std::vector<std::string> out;
    if (auto* view = dynamic_cast<wxDataViewCtrl*>(list)) {
        const std::vector<wxDataViewColumn*> cols = shown_columns(*view);
        for (std::size_t i = 0; i < cols.size(); ++i)
            out.push_back(column_name(*view, *cols[i], i));
    } else if (auto* grid = dynamic_cast<wxGrid*>(list)) {
        for (const std::string& title : grid_titles(*grid))
            if (!title.empty())
                out.push_back(title);
    } else if (auto* items = dynamic_cast<wxListCtrl*>(list))
        out = list_ctrl_columns(*items);
    return out;
}

// ---- snapshot ---------------------------------------------------------------------------------

// How many rows of one list a snapshot lists; the rest count as omitted.
static constexpr std::size_t kMaxRowsPerList = 200;
// The same for the texts of one ImGui window.
static constexpr int kMaxTextsPerPanel = 200;

static bool matches_query(const UiNode& node, const SnapshotOptions& o)
{
    if (o.query.empty())
        return true;
    const std::string q = inspector_lower(o.query);
    return inspector_lower(node.label).find(q) != std::string::npos || inspector_lower(node.value).find(q) != std::string::npos ||
           inspector_lower(node.name).find(q) != std::string::npos || inspector_lower(node.cls).find(q) != std::string::npos ||
           inspector_lower(node.kind) == q || inspector_lower(node.option).find(q) != std::string::npos ||
           inspector_lower(node.window).find(q) != std::string::npos;
}

bool UiInspector::push(UiNode node, UiTarget target, std::vector<UiNode>& nodes, std::size_t& omitted, const SnapshotOptions& o)
{
    if (!matches_query(node, o))
        return false;
    if (int(nodes.size()) >= o.max_nodes) {
        ++omitted;
        return false;
    }
    node.ref = add_ref(std::move(target));
    nodes.push_back(std::move(node));
    return true;
}

std::string UiInspector::add_ref(UiTarget target)
{
    const uint64_t generation = m_ui_generation();
    std::function<bool()> alive;
    char                  kind = 'w';
    switch (target.kind) {
    case UiTarget::Kind::Window: {
        wxWeakRef<wxWindow> weak = target.window;
        const int           page = target.page;
        const std::string   text = target.name;
        alive = [weak, page, text] {
            wxWindow* w = weak.get();
            if (w == nullptr || page < 0)
                return w != nullptr;
            auto* book = dynamic_cast<wxBookCtrlBase*>(w);
            return book != nullptr && page < int(book->GetPageCount()) && into_u8(book->GetPageText(size_t(page))) == text;
        };
        break;
    }
    case UiTarget::Kind::MenuItem: {
        kind = 'm';
        const int id = target.menu_id;
        const std::string path = target.menu_path;
        alive = [id, path] {
            std::string now;
            return find_menu_item(id, &now) != nullptr && now == path;
        };
        break;
    }
    case UiTarget::Kind::Tool: {
        kind  = 't';
        alive = [weak = target.window, id = target.tool_id] {
            auto* bar = dynamic_cast<wxAuiToolBar*>(weak.get());
            return bar != nullptr && bar->FindTool(id) != nullptr;
        };
        break;
    }
    case UiTarget::Kind::Row: {
        kind  = 'r';
        alive = [weak = target.window, path = target.row_path, twin = target.row_twin] {
            wxWindow* w = weak.get();
            return w != nullptr && find_row(*w, path, twin).has_value();
        };
        break;
    }
    case UiTarget::Kind::Region: {
        kind  = 'p';
        // Whether the part is still painted is asked when it is clicked (find_region()).
        alive = [weak = target.window] { return weak.get() != nullptr; };
        break;
    }
    case UiTarget::Kind::ImGuiItem: {
        kind  = 'g';
        alive = [weak = target.window] { return weak.get() != nullptr; };
        break;
    }
    }
    return m_refs.add(kind, generation, std::move(target), std::move(alive));
}

void UiInspector::add_menus(wxMenu* menu, const std::string& path, wxWindow* frame, int depth, std::vector<UiNode>& nodes,
                            std::size_t& omitted, const SnapshotOptions& o)
{
    for (wxMenuItem* item : menu->GetMenuItems()) {
        if (item->IsSeparator() || !listed_menu_item(*item))
            continue;
        const std::string label = menu_label(*item);
        const std::string here  = menu_path(path, label);
        UiNode node;
        node.kind    = item->IsSubMenu() ? "menu" : "menu_item";
        node.label   = label;
        node.enabled = menu_item_reachable(*item);
        node.depth   = depth;
        if (item->IsCheckable())
            node.checked = item->IsChecked() ? 1 : 0;
        if (item->IsSubMenu()) {
            // Submenus are listed for structure; their items carry the refs.
            if (o.query.empty() && int(nodes.size()) < o.max_nodes) {
                node.ref = "-";
                nodes.push_back(node);
            }
            add_menus(item->GetSubMenu(), here, frame, depth + 1, nodes, omitted, o);
            continue;
        }
        UiTarget t;
        t.kind      = UiTarget::Kind::MenuItem;
        t.window    = frame;
        t.menu_id   = item->GetId();
        t.menu_path = here;
        t.locator   = {{"menu", here}};
        push(std::move(node), std::move(t), nodes, omitted, o);
    }
}

namespace {

GLCanvas3D* canvas_for_window(wxWindow* w)
{
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr || w == nullptr)
        return nullptr;
    auto match = [w](GLCanvas3D* canvas) { return canvas != nullptr && canvas->get_wxglcanvas() == w; };
    if (match(plater->get_view3D_canvas3D()))
        return plater->get_view3D_canvas3D();
    if (match(plater->get_preview_canvas3D()))
        return plater->get_preview_canvas3D();
    if (match(plater->get_assmeble_canvas3D()))
        return plater->get_assmeble_canvas3D();
    if (ShowcaseView* view = plater->get_showcase_view(); view != nullptr && match(view->get_canvas3d()))
        return view->get_canvas3d();
    return nullptr;
}

std::string imgui_item_name(const ImGuiWrapper::RecordedItem& item)
{
    return item.name.empty() ? imgui_label_name(item.label) : item.name;
}

std::string imgui_item_window(const ImGuiWrapper::RecordedItem& item)
{
    return item.window_name.empty() ? imgui_window_label(item.window) : item.window_name;
}

std::string imgui_kind(const ImGuiWrapper::RecordedItem& item)
{
    if (!item.kind.empty())
        return item.kind;
    return (item.flags & ImGuiItemStatusFlags_Checkable) != 0 ? "checkbox" : "button";
}

} // namespace

namespace {

// Whether a person could click the part's point: inside the window, and the window's own part there not covered up.
Shown region_shown(wxWindow* w, const AgentRegion& region)
{
    if (!wxRect(w->GetClientSize()).Contains(region.at))
        return Shown::ScrolledOut;
    return shown_in(w, wxRect(w->ClientToScreen(region.at), wxSize(1, 1)));
}

// The parts `w` paints: those it names itself, and the rows of an open drop-down list (agent test mode).
std::vector<AgentRegion> regions_of(const wxWindow* w)
{
    if (const auto* painted = dynamic_cast<const HasAgentRegions*>(w))
        return painted->agent_regions();
    const auto* list = AgentTestMode::enabled() ? dynamic_cast<const ::DropDown*>(w) : nullptr;
    return list != nullptr && list->IsShown() ? drop_down_regions(*list) : std::vector<AgentRegion>();
}

// The part `t` stands for, as the window paints it now.
std::optional<AgentRegion> find_region(const UiTarget& t)
{
    int twin = 0;
    for (const AgentRegion& region : regions_of(t.window.get()))
        if (region_name(region) == t.name && twin++ == t.row_twin)
            return region;
    return std::nullopt;
}

} // namespace

void UiInspector::walk(wxWindow* w, int depth, std::vector<UiNode>& nodes, std::size_t& omitted, const SnapshotOptions& o)
{
    // A dialog the system draws has no wx windows inside and may not report itself shown while its box is up: it
    // is one line that says so.
    if (auto* dialog = dynamic_cast<wxDialog*>(w); dialog != nullptr && is_native_dialog(dialog)) {
        UiNode node;
        node.kind  = "dialog";
        node.cls   = short_class(w);
        node.label = label_of(w);
        node.note  = is_picker(dialog) ? "waits for a path: app_state.dialogs says what it asks for, dialog_answer {path} answers it" :
                                         "drawn by the system: its text and buttons cannot be read";
        node.depth = depth;
        UiTarget t;
        t.kind    = UiTarget::Kind::Window;
        t.window  = w;
        t.locator = {{"class", node.cls}};
        push(std::move(node), std::move(t), nodes, omitted, o);
        return;
    }
    if (o.visible_only && !w->IsShownOnScreen())
        return;
    const std::string kind = kind_of(w);
    const std::string name = meaningful_name(w);
    std::string       label = label_of(w);
    const bool        top   = dynamic_cast<wxTopLevelWindow*>(w) != nullptr;
    const bool        popup = kind == "popup";
    const bool interesting  = top || (!kind.empty() && (kind != "label" || !label.empty())) || !name.empty();
    const bool        list  = is_row_list(w);
    int        child_depth  = depth;
    if (interesting) {
        UiNode node;
        node.kind    = kind.empty() ? "panel" : kind;
        node.cls     = short_class(w);
        node.value   = value_of(w);
        node.label   = label == node.value ? std::string() : label;
        node.name    = name;
        node.option  = option_key_of(w);
        node.enabled = w->IsEnabled();
        node.focused = has_focus(w);
        node.checked = checked_of(w);
        node.depth   = depth;
        if (list) {
            if (const std::vector<std::string> columns = list_columns(w); columns.size() > 1)
                node.note = "columns: " + joined(columns, " | ");
        } else if (kind == "selector") {
            if (const std::optional<SelectorChoices> choices = selector_choices(w)) {
                node.note      = selector_note(*choices);
                node.selection = choices->selected;
            }
        } else if (kind == "combo" || kind == "choice" || kind == "list") {
            // What widget_set can pick, cut short for a long list: the sidebar alone has a dozen preset lists.
            // selection (0-based) disambiguates rows that share a label.
            if (const std::optional<Choices> choices = choices_of(w)) {
                if (kind != "list")
                    node.note = options_note(choices->labels, kListedOptions);
                node.selection = choices->selected;
                // What a preset list says about the row it shows (the preset's description) is a hover text only.
                if (auto* ours = dynamic_cast<::ComboBox*>(w); ours != nullptr && choices->selected >= 0) {
                    const std::string tip = into_u8(ours->GetItemTooltip(unsigned(choices->selected)));
                    if (!tip.empty() && tip != choices->labels[std::size_t(choices->selected)])
                        node.note += "; row tooltip: " + tip;
                }
            }
        } else if (const json place = drop_down_place(w); !place.empty())
            node.note = (place["rows"].get<int>() == 0 ? std::string("no row matches") :
                                                         "scrolled to rows " + std::to_string(place["first_row"].get<int>()) + " to " +
                                                             std::to_string(place["last_row"].get<int>()) + " of " + std::to_string(place["rows"].get<int>())) +
                        (place.contains("filter") ? "; filter: " + place["filter"].get<std::string>() : "");
        else if (holds_secret(w))
            node.note = "value withheld";
        else if (kind == "canvas")
            node.note = "its ImGui buttons, menus, sliders and texts follow; gizmos and plate icons are not listed yet";
        else if (kind == "webview")
            node.note = "the page's elements are not listed yet";
        const wxPoint pos  = top || popup ? w->GetScreenPosition() : client_pos_in_tlw(w);
        const wxSize  size = w->GetSize();
        node.x = pos.x, node.y = pos.y, node.w = size.x, node.h = size.y;
        // Shown, yet nowhere a person could click it: scrolled out of its panel, or without room in its window.
        node.shown = shown_mark(shown_of(w));
        UiTarget t;
        t.kind   = UiTarget::Kind::Window;
        t.window = w;
        wxWindow* tlw = owning_window(w);
        // A web view's class differs per platform (WebKit, WebView2), so its locator names the kind.
        t.locator = {{"class", kind == "webview" ? kind : node.cls}};
        if (!label.empty())
            t.locator["label"] = label;
        if (!name.empty())
            t.locator["name"] = name;
        if (!node.option.empty())
            t.locator = {{"option", node.option}};
        // The main window's title follows the project name, so its widgets are found without it.
        if (tlw != nullptr && tlw != w && tlw != wxGetApp().mainframe)
            t.locator["within"] = label_of(tlw);
        push(std::move(node), std::move(t), nodes, omitted, o);
        child_depth = depth + 1;
    }
    if (top && w == wxGetApp().mainframe && o.include_menus) {
        const auto menus = main_menus();
        // Each menu tree's handlers run once: Windows' top bar holds the menus after File in one menu.
        std::set<wxMenu*> updated;
        for (const auto& entry : menus)
            if (updated.insert(&menu_root(*entry.second)).second)
                update_menu_ui(*entry.second, *w);
        for (const auto& [label_text, menu] : menus) {
            // A menu without a name of its own has no line: its items and submenus are listed at its place.
            if (!label_text.empty() && o.query.empty() && int(nodes.size()) < o.max_nodes) {
                UiNode m;
                m.ref   = "-";
                m.kind  = "menu";
                m.label = label_text;
                m.depth = child_depth;
                nodes.push_back(m);
            }
            add_menus(menu, label_text, w, label_text.empty() ? child_depth : child_depth + 1, nodes, omitted, o);
        }
    }
    // A toolbar's buttons (the title bar's File, Account, Calibration...): items the bar draws, so they are
    // listed here, apart from the menus some of them open (the "menu" lines above).
    if (auto* bar = dynamic_cast<wxAuiToolBar*>(w)) {
        const wxPoint origin = client_pos_in_tlw(w);
        for (const ToolbarItem& item : toolbar_items(*bar)) {
            UiNode tool;
            tool.kind    = "tool";
            tool.label   = item.label;
            tool.name    = item.name;
            tool.enabled = item.enabled && w->IsEnabled();
            tool.checked = item.checked;
            tool.depth   = child_depth;
            tool.x = origin.x + item.x, tool.y = origin.y + item.y, tool.w = item.w, tool.h = item.h;
            if (item.w > 0 && item.h > 0)
                tool.shown = shown_mark(shown_in(w, wxRect(w->ClientToScreen(wxPoint(item.x, item.y)), wxSize(item.w, item.h))));
            UiTarget t;
            t.kind    = UiTarget::Kind::Tool;
            t.window  = w;
            t.tool_id = item.id;
            t.locator = {{"tool", item.label.empty() ? item.name : item.label}};
            if (const std::string within = within_of(w); !within.empty())
                t.locator["within"] = within;
            push(std::move(tool), std::move(t), nodes, omitted, o);
        }
    }
    // A notebook's pages, so one can be picked by its tab.
    if (auto* book = dynamic_cast<wxBookCtrlBase*>(w); book != nullptr && kind == "tabs" && has_page_titles(*book))
        for (size_t i = 0; i < book->GetPageCount(); ++i) {
            UiNode page;
            page.kind    = "tab";
            page.label   = into_u8(book->GetPageText(i));
            page.checked = book->GetSelection() == int(i) ? 1 : 0;
            page.depth   = child_depth;
            UiTarget t;
            t.kind    = UiTarget::Kind::Window;
            t.window  = book;
            t.page    = int(i);
            t.name    = page.label;
            t.locator = {{"tab", page.label}};
            if (wxWindow* tlw = owning_window(book); tlw != nullptr && tlw != wxGetApp().mainframe)
                t.locator["within"] = label_of(tlw);
            push(std::move(page), std::move(t), nodes, omitted, o);
        }
    // A list's rows; row locators find them again by their labels.
    if (list) {
        std::vector<ListRow> rows = list_rows(w, kMaxRowsPerList + 1);
        if (rows.size() > kMaxRowsPerList) {
            rows.pop_back();
            ++omitted;
        }
        for (ListRow& r : rows) {
            UiNode row;
            row.kind    = "row";
            row.label   = r.path.back();
            row.value   = r.value;
            row.checked = r.checked;
            row.enabled = r.enabled && w->IsEnabled();
            row.note    = r.selected ? "selected" : "";
            row.depth   = child_depth + r.depth;
            UiTarget t;
            t.kind     = UiTarget::Kind::Row;
            t.window   = w;
            t.locator  = {{"row", row_locator(r.path)}};
            if (const std::string within = within_of(w); !within.empty())
                t.locator["within"] = within;
            t.row_path = std::move(r.path);
            t.row_twin = r.twin;
            push(std::move(row), std::move(t), nodes, omitted, o);
        }
    }
    // The parts of a window that paints itself: project tiles, nozzle tiles, the rows of an open drop-down list.
    if (const std::vector<AgentRegion> regions = regions_of(w); !regions.empty()) {
        const wxPoint              origin = client_pos_in_tlw(w);
        std::map<std::string, int> seen;
        for (const AgentRegion& region : regions) {
            UiNode part;
            part.kind    = region.kind;
            part.label   = into_u8(region.label);
            part.value   = into_u8(region.value);
            part.enabled = w->IsEnabled() && region.enabled;
            part.option  = region.option;
            part.checked = region.checked;
            part.depth   = child_depth;
            part.x = origin.x + region.rect.x, part.y = origin.y + region.rect.y, part.w = region.rect.width, part.h = region.rect.height;
            part.shown   = shown_mark(region_shown(w, region));
            UiTarget t;
            t.kind     = UiTarget::Kind::Region;
            t.window   = w;
            t.name     = region_name(region);
            t.row_twin = seen[t.name]++;
            t.locator  = {{part.kind, part.label}};
            if (!region.option.empty())
                t.locator["option"] = region.option;
            push(std::move(part), std::move(t), nodes, omitted, o);
        }
    }
    // The 3D canvas lists the ImGui items of its last frame; gizmos and plate icons stay unlisted.
    if (kind == "canvas") {
        if (GLCanvas3D* canvas = canvas_for_window(w))
            add_imgui_items(*canvas, child_depth, nodes, omitted, o);
        return;
    }
    // Web views are listed by their own means; the composite inputs are one control to the agent,
    // not their inner text field and buttons; a table's inner windows are its rows.
    if (kind == "webview" || kind == "html" || kind == "text" || kind == "spin" || kind == "combo" || kind == "checkbox" ||
        kind == "selector" || dynamic_cast<wxGrid*>(w) != nullptr)
        return;
    // Popups are listed after the window they belong to (snapshot()).
    for (wxWindow* child : w->GetChildren())
        if (dynamic_cast<wxTopLevelWindow*>(child) == nullptr && dynamic_cast<wxPopupWindow*>(child) == nullptr && !skipped_by_walks(child))
            walk(child, child_depth, nodes, omitted, o);
}

void UiInspector::add_imgui_items(GLCanvas3D& canvas, int depth, std::vector<UiNode>& nodes, std::size_t& omitted, const SnapshotOptions& o)
{
    ImGuiWrapper* imgui = wxGetApp().imgui();
    if (imgui == nullptr)
        return;
    // The items are what the last frame drew. A shown canvas is drawn now so the list matches it.
    // widget_list runs on the UI thread, also inside a nested event loop (it is an Inspect call, which
    // works behind a modal dialog), and such a loop can run while a canvas is inside render(). The
    // ImGui frame is shared by every canvas, so a second canvas drawn then would end the first one's
    // frame under it (render_and_capture refuses the same way). Then the last published frame is listed.
    if (canvas.get_wxglcanvas() != nullptr && canvas.get_wxglcanvas()->IsShownOnScreen() && !GLCanvas3D::is_frame_in_progress()) {
        canvas.set_as_dirty();
        canvas.render();
    }
    const auto items = imgui->recorded_items(&canvas);
    const auto texts = imgui->recorded_texts(&canvas);
    const float scale = canvas.get_scale() > 0.f ? canvas.get_scale() : 1.f;

    struct Entry
    {
        float y, x;
        int   item;      // of `items`, or -1
        int   text = -1; // of `texts`
    };
    float row_slack = 4.f; // how far apart the middles of things in one row may be
    std::vector<std::string>              windows;
    std::map<std::string, std::vector<Entry>> entries;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const std::string label = clean_imgui_label(items[i].label);
        if (label.empty() && imgui_item_name(items[i]).empty())
            continue;
        if (entries.find(items[i].window) == entries.end())
            windows.push_back(items[i].window);
        entries[items[i].window].push_back({items[i].y + items[i].h / 2.f, items[i].x, int(i)});
    }
    // A text stands in the row of its first line.
    for (std::size_t i = 0; i < texts.size(); ++i) {
        const ImGuiWrapper::RecordedText& text = texts[i];
        if (bool cut = false; clean_imgui_text(text.text, cut).empty()) // an icon, or nothing
            continue;
        if (entries.find(text.window) == entries.end())
            windows.push_back(text.window);
        entries[text.window].push_back({text.y + std::min(text.h, text.line_h) / 2.f, text.x, -1, int(i)});
        row_slack = std::max(row_slack, text.line_h / 2.f);
    }

    auto window_label = [&](const std::string& window) {
        for (const Entry& e : entries[window]) {
            const std::string& named = e.item < 0 ? texts[std::size_t(e.text)].window_name : items[std::size_t(e.item)].window_name;
            if (!named.empty())
                return named;
            if (e.item < 0 && texts[std::size_t(e.text)].tooltip)
                return std::string("tooltip");
        }
        return imgui_window_label(window);
    };

    for (const std::string& window : windows) {
        if (o.query.empty() && int(nodes.size()) < o.max_nodes) {
            UiNode header;
            header.ref   = "-";
            header.kind  = "imgui_window";
            header.label = window_label(window);
            header.depth = depth;
            nodes.push_back(std::move(header));
        } else if (o.query.empty()) {
            ++omitted;
        }

        std::vector<Entry>& list = entries[window];
        std::stable_sort(list.begin(), list.end(), [](const Entry& a, const Entry& b) { return a.y < b.y; });
        for (auto row = list.begin(); row != list.end();) {
            const auto end = std::find_if(row, list.end(), [&](const Entry& e) { return e.y - row->y > row_slack; });
            std::stable_sort(row, end, [](const Entry& a, const Entry& b) { return a.x < b.x; });
            row = end;
        }
        int texts_listed = 0;
        for (const Entry& e : list) {
            if (e.item < 0) {
                // Nothing to click, so no ref.
                const ImGuiWrapper::RecordedText& text = texts[std::size_t(e.text)];
                bool                              cut  = false;
                UiNode                            node;
                node.ref     = "-";
                node.kind    = "imgui_text";
                node.label   = clean_imgui_text(text.text, cut);
                node.window  = window_label(window);
                node.enabled = !text.disabled;
                node.note    = text.tone;
                for (const char* mark : {cut ? "cut" : "", text.clipped ? "clipped" : text.cut ? "partly clipped" : ""})
                    if (*mark != 0)
                        node.note += (node.note.empty() ? "" : ", ") + std::string(mark);
                node.depth = depth + 1;
                node.x     = int(std::lround(text.x / scale));
                node.y     = int(std::lround(text.y / scale));
                node.w     = int(std::lround(text.w / scale));
                node.h     = int(std::lround(text.h / scale));
                if (!matches_query(node, o))
                    continue;
                if (int(nodes.size()) >= o.max_nodes || texts_listed++ >= kMaxTextsPerPanel)
                    ++omitted;
                else
                    nodes.push_back(std::move(node));
                continue;
            }
            const ImGuiWrapper::RecordedItem& item = items[std::size_t(e.item)];
            const std::string                 name = imgui_item_name(item);
            const std::string                 label = clean_imgui_label(item.label);
            UiNode                            node;
            node.kind    = "imgui";
            node.cls     = imgui_kind(item);
            node.label   = label;
            node.name    = name == node.label ? std::string() : name;
            node.value   = secret_input(item.kind, item.name, item.label) ? std::string() : item.value;
            node.window  = imgui_item_window(item);
            node.focused = item.focused;
            node.enabled = !item.disabled;
            if (item.flags & ImGuiItemStatusFlags_Checkable)
                node.checked = (item.flags & ImGuiItemStatusFlags_Checked) ? 1 : 0;
            if (item.clipped)
                node.note = "clipped";
            node.depth = depth + 1;
            node.x     = int(std::lround(item.x / scale));
            node.y     = int(std::lround(item.y / scale));
            node.w     = int(std::lround(item.w / scale));
            node.h     = int(std::lround(item.h / scale));
            UiTarget t;
            t.kind     = UiTarget::Kind::ImGuiItem;
            t.window   = canvas.get_wxglcanvas();
            t.canvas   = &canvas;
            t.imgui_id = item.id;
            t.name     = name.empty() ? label : name;
            t.locator  = {{"imgui", t.name}, {"window", node.window}};
            push(std::move(node), std::move(t), nodes, omitted, o);
        }
    }
}

std::vector<wxWindow*> UiInspector::snapshot_roots(const SnapshotOptions& o)
{
    std::vector<wxWindow*> roots;
    // A window, then the popups that opened from it, before any window above it.
    auto with_popups = [&roots](wxWindow* top) {
        roots.push_back(top);
        for (wxWindow* popup : popups_of(top))
            roots.push_back(popup);
    };
    if (o.root == "dialog") {
        if (wxDialog* d = m_modals.top())
            with_popups(d);
        else
            throw ToolFailure("No modal dialog is open");
    } else if (o.root == "main") {
        if (wxGetApp().mainframe == nullptr)
            throw ToolFailure("The main window is not up yet");
        with_popups(wxGetApp().mainframe);
    } else if (o.root == "popup") {
        for (wxTopLevelWindow* tlw : top_level_windows(m_modals))
            for (wxWindow* popup : popups_of(tlw))
                roots.push_back(popup);
    } else if (o.root == "all" || o.root.empty()) {
        for (wxTopLevelWindow* tlw : top_level_windows(m_modals))
            with_popups(tlw);
    } else {
        // A window's ref as the root comes with resolve(), in the input slice.
        throw ToolFailure("target must be all, main, dialog or popup");
    }
    return roots;
}

json UiInspector::snapshot(const SnapshotOptions& o)
{
    std::vector<UiNode> nodes;
    std::size_t         omitted = 0;
    for (wxWindow* root : snapshot_roots(o))
        walk(root, 0, nodes, omitted, o);
    json out{{"tree", format_snapshot(nodes, omitted)}, {"nodes", nodes.size()}};
    if (omitted > 0)
        out["omitted"] = omitted;
    json dialogs = m_modals.snapshot();
    if (!dialogs.empty())
        out["dialogs"] = std::move(dialogs);
    return out;
}

json UiInspector::window_entry(wxTopLevelWindow& tlw, bool modal)
{
    const bool        main  = &tlw == wxGetApp().mainframe;
    auto*             dlg   = dynamic_cast<wxDialog*>(&tlw);
    const std::string title = label_of(&tlw);
    json w{{"title", title},
           {"kind", main ? "main" : dynamic_cast<wxAuiFloatingFrame*>(&tlw) != nullptr ? "panel" : dlg != nullptr ? "dialog" : "window"},
           {"modal", modal}};
    if (tlw.GetName() == kHiddenFromAutomation) {
        w["hidden"] = true;
    } else if (dlg != nullptr && is_native_dialog(dlg)) {
        // The system draws it: no tool reaches into it yet.
        w["native"] = true;
    } else {
        // The locator widget_list gives the window, so a journal records the same.
        UiTarget t;
        t.kind    = UiTarget::Kind::Window;
        t.window  = &tlw;
        t.locator = {{"class", short_class(&tlw)}};
        if (!title.empty())
            t.locator["label"] = title;
        if (const std::string name = meaningful_name(&tlw); !name.empty())
            t.locator["name"] = name;
        w["ref"] = add_ref(std::move(t));
        const wxPoint pos = tlw.GetScreenPosition();
        w["x"] = pos.x, w["y"] = pos.y;
        const wxSize size = tlw.GetSize();
        w["width"] = size.x, w["height"] = size.y;
        w["state"] = tlw.IsIconized() ? "minimized" : tlw.IsFullScreen() ? "fullscreen" : tlw.IsMaximized() ? "maximized" : "normal";
        // The main window's style leaves wxRESIZE_BORDER out on macOS, where a person resizes it all the same.
        w["resizable"] = main || tlw.HasFlag(wxRESIZE_BORDER);
    }
    return w;
}

json UiInspector::popup_entry(wxWindow& popup, wxTopLevelWindow& owner)
{
    const std::string title = label_of(&popup);
    json p{{"title", title}, {"kind", "popup"}, {"modal", false}, {"owner", label_of(&owner)}, {"class", short_class(&popup)}};
    // The locator widget_list gives the popup.
    UiTarget t;
    t.kind    = UiTarget::Kind::Window;
    t.window  = &popup;
    t.locator = {{"class", short_class(&popup)}};
    if (!title.empty())
        t.locator["label"] = title;
    if (const std::string name = meaningful_name(&popup); !name.empty())
        t.locator["name"] = name;
    if (&owner != wxGetApp().mainframe)
        t.locator["within"] = label_of(&owner);
    p["ref"] = add_ref(std::move(t));
    const wxPoint pos = popup.GetScreenPosition();
    p["x"] = pos.x, p["y"] = pos.y;
    const wxSize size = popup.GetSize();
    p["width"] = size.x, p["height"] = size.y;
    if (json place = drop_down_place(&popup); !place.empty())
        p["scrolled"] = std::move(place);
    return p;
}

json UiInspector::windows()
{
    const std::vector<wxDialog*> modals = m_modals.stack();
    json                         out    = json::array();
    // A window, then the popups open from it: the ones widget_list lists for the target popup.
    const auto add = [this, &out](wxTopLevelWindow& tlw, bool modal) {
        out.push_back(window_entry(tlw, modal));
        if (tlw.GetName() == kHiddenFromAutomation)
            return;
        for (wxWindow* popup : popups_of(&tlw))
            out.push_back(popup_entry(*popup, tlw));
    };
    if (wxGetApp().mainframe != nullptr && wxGetApp().mainframe->IsShown())
        add(*wxGetApp().mainframe, false);
    for (wxWindow* w : wxTopLevelWindows) {
        auto* tlw = dynamic_cast<wxTopLevelWindow*>(w);
        if (tlw == nullptr || !tlw->IsShown() || tlw == wxGetApp().mainframe || std::find(modals.begin(), modals.end(), tlw) != modals.end())
            continue;
        auto* dlg = dynamic_cast<wxDialog*>(tlw);
        add(*tlw, dlg != nullptr && dlg->IsModal());
    }
    // A native dialog may not report itself shown while its box is up.
    for (wxDialog* d : modals)
        if (d->IsShown() || is_native_dialog(d))
            add(*d, true);
    return out;
}

wxTopLevelWindow* UiInspector::top_level(const std::string& ref)
{
    std::string     err;
    const UiTarget* t = m_refs.resolve(ref, m_ui_generation(), err);
    if (t == nullptr)
        throw ToolFailure(err, {{"code", "stale_ref"}});
    wxWindow* w = t->kind == UiTarget::Kind::Window && t->page < 0 ? t->window.get() : nullptr;
    if (t->kind == UiTarget::Kind::Window && t->page < 0 && w == nullptr)
        throw ToolFailure("The window is gone; call window_list again", {{"code", "stale_ref"}});
    auto* tlw = dynamic_cast<wxTopLevelWindow*>(w);
    if (tlw == nullptr)
        throw ToolFailure("That ref is no window: give main, canvas, dialog or a window's ref from window_list", {{"code", "unsupported"}});
    if (hidden_from_automation(tlw))
        throw ToolFailure("That window is hidden from automation", {{"code", "hidden"}});
    return tlw;
}

wxNonOwnedWindow* UiInspector::window_or_popup(const std::string& ref)
{
    std::string     err;
    const UiTarget* t = m_refs.resolve(ref, m_ui_generation(), err);
    if (t != nullptr && t->kind == UiTarget::Kind::Window && t->page < 0)
        if (auto* popup = dynamic_cast<wxPopupWindow*>(t->window.get())) {
            if (hidden_from_automation(popup))
                throw ToolFailure("That window is hidden from automation", {{"code", "hidden"}});
            return popup;
        }
    return top_level(ref);
}

// ---- click ------------------------------------------------------------------------------------

namespace {

// Hands a command event to the window's own handler, as the control does when a person clicks it.
void send_command(wxWindow* w, wxEventType type, int value = 0)
{
    wxCommandEvent event(type, w->GetId());
    event.SetEventObject(w);
    event.SetInt(value);
    w->GetEventHandler()->ProcessEvent(event);
}

// What a click does to the window, by its class; empty for a class this slice does not click. Only what a real
// click sends: a button's press (press_button()), and a toggle's new value with its wxEVT_TOGGLEBUTTON or wxEVT_CHECKBOX.
std::function<void(wxWindow*)> click_action(wxWindow* w, const ModalTracker& modals)
{
    if (auto* check = dynamic_cast<wxCheckBox*>(w)) {
        if (check->Is3State())
            return {};
        return [](wxWindow* x) {
            auto* c = static_cast<wxCheckBox*>(x);
            c->SetValue(!c->GetValue());
            send_command(x, wxEVT_CHECKBOX, c->GetValue() ? 1 : 0);
        };
    }
    if (dynamic_cast<wxBitmapToggleButton*>(w) != nullptr) // our CheckBox and SwitchButton too
        return [](wxWindow* x) {
            auto* t = static_cast<wxBitmapToggleButton*>(x);
            t->SetValue(!t->GetValue());
            send_command(x, wxEVT_TOGGLEBUTTON, t->GetValue() ? 1 : 0);
        };
    if (dynamic_cast<wxToggleButton*>(w) != nullptr)
        return [](wxWindow* x) {
            auto* t = static_cast<wxToggleButton*>(x);
            t->SetValue(!t->GetValue());
            send_command(x, wxEVT_TOGGLEBUTTON, t->GetValue() ? 1 : 0);
        };
    if (dynamic_cast<wxButton*>(w) != nullptr || dynamic_cast<::Button*>(w) != nullptr || dynamic_cast<::SideButton*>(w) != nullptr)
        return [&modals](wxWindow* x) { press_button(x, modals); };
    // Static text / Label that opens something on a click (e.g. Nozzles "Settings ›" binds LEFT_UP).
    if (dynamic_cast<wxStaticText*>(w) != nullptr)
        return [](wxWindow* x) {
            const wxSize  sz = x->GetClientSize();
            const wxPoint pt(std::max(0, sz.x / 2), std::max(0, sz.y / 2));
            auto fire = [x, pt](wxEventType type) {
                wxMouseEvent event(type);
                event.SetEventObject(x);
                event.SetId(x->GetId());
                event.m_x = pt.x;
                event.m_y = pt.y;
                if (type == wxEVT_LEFT_DOWN || type == wxEVT_LEFT_DCLICK)
                    event.m_leftDown = true;
                x->GetEventHandler()->ProcessEvent(event);
            };
            fire(wxEVT_LEFT_DOWN);
            fire(wxEVT_LEFT_UP);
        };
    // Our combo box: a press opens its list or closes the open one. A row is picked by widget_set.
    if (dynamic_cast<::ComboBox*>(w) != nullptr)
        return [](wxWindow* x) {
            wxMouseEvent event(wxEVT_LEFT_DOWN);
            event.SetEventObject(x);
            event.SetId(x->GetId());
            event.m_leftDown = true;
            x->GetEventHandler()->ProcessEvent(event);
        };
    return {};
}

// Whether `w` is on a page of the Bambu Device tab, or in a popup, dialog or window opened from one. Not the tab's own
// strip of pages and the printer's name beside it, which give no printer a command. Some of its questions are windows
// (DPIFrame) of the tab's book, and three kinds belong to the main window or to none: those are told by their class.
bool on_device_page(wxWindow* w)
{
    MainFrame* const    frame   = wxGetApp().mainframe;
    MonitorPanel* const monitor = frame != nullptr ? frame->m_monitor : nullptr;
    Tabbook* const      pages   = monitor != nullptr ? monitor->get_tabpanel() : nullptr;
    if (pages == nullptr)
        return false;
    wxWindow* below = nullptr;
    for (wxWindow* at = w; at != nullptr; below = at, at = at->GetParent()) {
        if (dynamic_cast<CalibrationDialog*>(at) != nullptr || dynamic_cast<SkipObjectsDialog*>(at) != nullptr ||
            dynamic_cast<PrintErrorDialog*>(at) != nullptr)
            return true;
        if (at == pages)
            return below != nullptr && (pages->FindPage(below) != wxNOT_FOUND || dynamic_cast<wxNonOwnedWindow*>(below) != nullptr);
    }
    return false;
}

PretendPrinter::ControlRefusal device_refusal(wxWindow* w)
{
    if (!on_device_page(w))
        return {};
    DeviceManager* const dev    = wxGetApp().getDeviceManager();
    const StatusPanel*   status = wxGetApp().mainframe->m_monitor->get_status_panel();
    return PretendPrinter::control_refusal(AgentTestMode::enabled(), dev != nullptr ? dev->pretend_printer() : nullptr,
                                           dev != nullptr ? dev->get_selected_machine() : nullptr, status != nullptr ? status->obj : nullptr);
}

// A control only the person at the computer may use (PersonOnly.hpp): nothing is queued.
void refuse_person_only(const wxWindow* w)
{
    if (const std::string why = person_only_reason(w); !why.empty())
        throw ToolFailure(why, {{"code", "person_only"}});
}

// The window of a target, for an action on it. Refused: one that is gone, hidden from automation, not shown or
// disabled, and, but for the wheel, which only scrolls there, one for the person only and a control of the Device tab
// without the pretend printer.
wxWindow* usable_window(const UiTarget& t, bool wheel = false)
{
    wxWindow* w = t.window.get();
    if (w == nullptr)
        throw ToolFailure("The element is gone; call widget_list again", {{"code", "stale_ref"}});
    if (hidden_from_automation(w))
        throw ToolFailure("That element is hidden from automation", {{"code", "hidden"}});
    if (!w->IsShownOnScreen())
        throw ToolFailure("That element is not shown", {{"code", "not_shown"}});
    if (!w->IsEnabled())
        throw ToolFailure("That element is disabled", {{"code", "disabled"}});
    if (!wheel) {
        refuse_person_only(w);
        refuse_real_device(w);
    }
    return w;
}

// A control a person cannot see is not acted on. One scrolled out of its panel is scrolled into view first, by
// the panel's own scrolling; one without room in its window (past its edge, or of no size) is refused. Called
// last, after every other refusal, so a refused call moves nothing. True when it scrolled.
bool bring_into_view(wxWindow* x)
{
    Shown shown    = shown_of(x);
    bool  scrolled = false;
    if (shown == Shown::ScrolledOut) {
        scrolled = scroll_into_view(x);
        shown    = shown_of(x);
    }
    if (shown == Shown::ScrolledOut)
        throw ToolFailure("That element is scrolled out of its panel and could not be scrolled into view",
                          {{"code", "not_shown"}, {"shown", "scrolled_out"}});
    if (shown != Shown::Visible)
        throw ToolFailure("That element is not visible in its window: it has no room there or lies past the window's edge "
                          "(widget_list marks it off-screen); a larger window may show it",
                          {{"code", "not_shown"}, {"shown", "off_screen"}});
    return scrolled;
}

// Whether a queued action may still run on the window it was asked for.
bool still_usable(wxWindow* w, bool wheel = false)
{
    return w != nullptr && w->IsShownOnScreen() && w->IsEnabled() && shown_of(w) == Shown::Visible && (wheel || device_refusal(w).code.empty());
}

// Review fix 2026-12-18 (owner D3): a field bound to a setting settings_set refuses (where a printer is reached, a
// program to run, a file to load) is refused for widget_set and for a toggle's widget_click too, with the same code
// refused_key, whatever kind of field it is (text, combo, spin, slider, checkbox) and before anything is queued.
void refuse_refused_field(const std::string& option)
{
    const std::string cls = refused_write_class_of_field(option);
    if (!cls.empty())
        throw ToolFailure("That field is the setting " + option + ", which is not changed from here: " + refused_class_reason(cls),
                          {{"code", "refused_key"}, {"key", option}, {"class", cls}});
}

} // namespace

void refuse_real_device(wxWindow* w)
{
    if (const PretendPrinter::ControlRefusal refusal = device_refusal(w); !refusal.code.empty())
        throw ToolFailure(refusal.why, {{"code", refusal.code}});
}

const UiTarget& UiInspector::input_target(const std::string& ref)
{
    std::string     err;
    const UiTarget* t = m_refs.resolve(ref, m_ui_generation(), err);
    if (t == nullptr)
        throw ToolFailure(err, {{"code", "stale_ref"}});
    // Behind a modal dialog only the dialog's own elements take a click or a value, as for a person: no menu item,
    // and no element of another window. Checked first, for every kind, and again when the queued action runs.
    wxDialog* const modal = m_modals.top();
    m_modals.require_not_held();
    if (modal != nullptr && ((t->kind != UiTarget::Kind::Window && t->kind != UiTarget::Kind::Region) || t->window.get() == nullptr || owning_window(t->window.get()) != modal))
        throw ToolFailure("A modal dialog is open; only its own elements can be clicked or set", {{"code", "dialog_open"}, {"dialogs", m_modals.snapshot()}});
    return *t;
}

json UiInspector::click(const std::string& ref)
{
    const UiTarget*          t          = &input_target(ref);
    static const char* const kSupported =
        "a menu item, a button, a checkbox, switch or toggle, a notebook tab, a static text / Label, and one of our combo "
        "boxes (opens or closes its list)";

    if (t->kind == UiTarget::Kind::MenuItem) {
        std::string path;
        wxMenuItem* item  = find_menu_item(t->menu_id, &path);
        wxWindow*   frame = t->window.get();
        if (item == nullptr || frame == nullptr || path != t->menu_path)
            throw ToolFailure("The menu item is gone; call widget_list again", {{"code", "stale_ref"}});
        update_menu_ui(*item->GetMenu(), *frame);
        if (!menu_item_reachable(*item))
            throw ToolFailure("The menu item " + path + " is disabled", {{"code", "disabled"}});
        const int                 id = t->menu_id;
        const wxWeakRef<wxWindow> weak(frame);
        wxGetApp().CallAfter([this, id, path, weak] {
            if (m_modals.any_open()) // a dialog or a menu opened between the reply and this
                return;
            std::string now;
            wxMenuItem* again = find_menu_item(id, &now);
            wxWindow*   main  = weak.get();
            if (again == nullptr || main == nullptr || now != path || !menu_item_reachable(*again))
                return;
            int checked = -1;
            if (again->IsCheckable()) {
                again->Check(!again->IsChecked());
                checked = again->IsChecked() ? 1 : 0;
            }
            // The menu's own way of telling its handlers; a menu without one gets the event at the frame.
            if (!again->GetMenu()->SendEvent(id, checked)) {
                wxCommandEvent event(wxEVT_MENU, id);
                event.SetInt(checked);
                main->GetEventHandler()->ProcessEvent(event);
            }
        });
        return {{"queued", true}, {"clicked", path}, {"kind", "menu_item"}};
    }
    if (t->kind == UiTarget::Kind::Tool)
        // A toolbar button acts on the bar's own pointer handling, and most open a menu that waits for a person.
        throw ToolFailure(std::string("widget_click does not click a toolbar button yet (the menus the title bar's buttons open are "
                                      "listed as menu items); it clicks ") +
                              kSupported,
                          {{"code", "unsupported"}});
    if (t->kind == UiTarget::Kind::ImGuiItem)
        throw ToolFailure(std::string("widget_click does not click an ImGui item of the 3D canvas: canvas_click {at:{x, y}} does, at the item's place in "
                                      "widget_list; it clicks ") +
                              kSupported,
                          {{"code", "unsupported"}});
    if (t->kind == UiTarget::Kind::Region)
        return click_region(*t, false);
    if (t->kind != UiTarget::Kind::Window)
        throw ToolFailure(std::string("widget_click clicks the rows of an open drop-down list, not yet those of other lists; it clicks ") + kSupported,
                          {{"code", "unsupported"}});

    wxWindow* w = usable_window(*t);

    const wxWeakRef<wxWindow> weak(w);
    if (t->page >= 0) {
        auto* book = dynamic_cast<wxBookCtrlBase*>(w);
        if (book == nullptr || t->page >= int(book->GetPageCount()))
            throw ToolFailure("The tab is gone; call widget_list again", {{"code", "stale_ref"}});
        const int         page     = t->page;
        const std::string title    = t->name;
        const bool        scrolled = bring_into_view(w);
        wxGetApp().CallAfter([weak, page] {
            auto* still = dynamic_cast<wxBookCtrlBase*>(weak.get());
            if (still != nullptr && page < int(still->GetPageCount()) && still->IsEnabled())
                still->SetSelection(size_t(page)); // sends the page-changing and page-changed events
        });
        json reply{{"queued", true}, {"clicked", title}, {"kind", "tab"}};
        if (scrolled)
            reply["scrolled"] = true;
        return reply;
    }
    const std::function<void(wxWindow*)> action = click_action(w, m_modals);
    if (!action)
        throw ToolFailure("widget_click does not click a " + (kind_of(w).empty() ? std::string("panel") : kind_of(w)) + " (" + short_class(w) +
                              ") yet; it clicks " + kSupported,
                          {{"code", "unsupported"}});
    // A toggle bound to a refused setting (bbl_use_printhost, ...) is refused as widget_set refuses it.
    if (checked_of(w) >= 0)
        if (const std::string option = option_key_of(w); !option.empty())
            refuse_refused_field(option);
    const bool scrolled = bring_into_view(w);
    json reply{{"queued", true}, {"clicked", label_of(w)}, {"kind", kind_of(w)}};
    if (const int checked = checked_of(w); checked >= 0)
        reply["checked_before"] = checked == 1;
    if (scrolled)
        reply["scrolled"] = true;
    wxGetApp().CallAfter([this, weak, action] {
        wxWindow* still = weak.get();
        if (!m_modals.held() && still_usable(still))
            action(still);
    });
    return reply;
}

namespace {

// Hands the window's own handlers a press and a release of a mouse button at `at`, in this process. False when a menu
// or a dialog came up in between (its loop took the release, as a real one's does) or the window went. `hover` moves the
// pointer there first, for a window that learns from the movement what is under it.
bool send_mouse_click(wxWindow* w, const wxPoint& at, bool right, const ModalTracker& modals, bool* handled = nullptr, bool hover = false)
{
    const wxWeakRef<wxWindow> weak(w);
    const std::uint64_t       before = modals.opened();
    std::vector<wxEventType>  types;
    if (hover)
        types.push_back(wxEVT_MOTION);
    types.push_back(right ? wxEVT_RIGHT_DOWN : wxEVT_LEFT_DOWN);
    types.push_back(right ? wxEVT_RIGHT_UP : wxEVT_LEFT_UP);
    for (const wxEventType type : types) {
        wxMouseEvent event(type);
        event.SetEventObject(w);
        event.SetId(w->GetId());
        event.m_x         = at.x;
        event.m_y         = at.y;
        event.m_rightDown = type == wxEVT_RIGHT_DOWN;
        event.m_leftDown  = type == wxEVT_LEFT_DOWN;
        const bool done = w->GetEventHandler()->ProcessEvent(event);
        if (handled != nullptr)
            *handled = done;
        if (weak.get() == nullptr || modals.opened() != before)
            return false;
    }
    return true;
}

} // namespace

json UiInspector::click_region(const UiTarget& t, bool right)
{
    wxWindow* const            w      = usable_window(t);
    std::optional<AgentRegion> region = find_region(t);
    if (!region)
        throw ToolFailure("That part is not shown any more; call widget_list again", {{"code", "stale_ref"}});
    if (region->no_click[0] != '\0')
        throw ToolFailure(region->no_click, {{"code", region->enabled ? "unsupported" : "disabled"}, {"kind", region->kind}});
    auto* const list = dynamic_cast<::DropDown*>(w);
    if (list != nullptr && right)
        throw ToolFailure("The rows of a drop-down list take a left-click only; the list's own menu is its combo box's", {{"code", "unsupported"}});
    // A row picked in the open list sets the same setting as widget_set on its combo box.
    const std::string list_option = list != nullptr && list->GetParent() != nullptr ? option_key_of(list->GetParent()) : std::string();
    if (!list_option.empty())
        refuse_refused_field(list_option);
    if (!right && !region->left)
        throw ToolFailure(std::string("A ") + region->kind + " takes a right-click only here: " + region->left_instead, {{"code", "unsupported"}});
    if (!region->option.empty())
        refuse_refused_field(region->option);
    // A search result is a window of its own in a list that scrolls, as any other row's control; a group of settings is
    // a tall one, of which the panel shows a part.
    bool scrolled = false;
    if (region_shown(w, *region) != Shown::Visible && wxRect(w->GetClientSize()).Contains(region->at))
        scrolled = scroll_into_view(w, region->rect);
    if (list != nullptr && region_shown(w, *region) != Shown::Visible && list->ScrollToItem(region->item)) {
        scrolled = true;
        region   = find_region(t); // where the row is now
        if (!region)
            throw ToolFailure("That part is not shown any more; call widget_list again", {{"code", "stale_ref"}});
    }
    if (region_shown(w, *region) != Shown::Visible)
        throw ToolFailure("That part is scrolled out of its list or has no room in the window", {{"code", "not_shown"}});
    const wxWeakRef<wxWindow> weak(w);
    wxGetApp().CallAfter([this, weak, t, right] {
        wxWindow* still = weak.get();
        if (m_modals.held() || !still_usable(still))
            return;
        const std::optional<AgentRegion> now = find_region(t);
        if (!now || region_shown(still, *now) != Shown::Visible)
            return;
        if (now->repaint) {
            still->Refresh();
            still->Update();
        }
        send_mouse_click(still, now->at, right, m_modals, nullptr, now->hover);
    });
    json reply{{"queued", true}, {"clicked", into_u8(region->label)}, {"kind", region->kind}, {"button", right ? "right" : "left"}};
    if (!region->option.empty() || !list_option.empty())
        reply["option"] = region->option.empty() ? list_option : region->option;
    if (list != nullptr)
        reply["index"] = region->item;
    if (scrolled)
        reply["scrolled"] = true;
    return reply;
}

json UiInspector::right_click(const std::string& ref)
{
    const UiTarget& t = input_target(ref);
    if (t.kind == UiTarget::Kind::Region)
        return click_region(t, true);
    if (t.kind != UiTarget::Kind::Window || t.page >= 0)
        throw ToolFailure("A right-click goes to a control, a project_tile or a nozzle_tile; object_menu reads an object row's menu",
                          {{"code", "unsupported"}});
    wxWindow* const   w    = usable_window(t);
    const std::string kind = kind_of(w);
    if (kind == "canvas" || kind == "webview")
        throw ToolFailure(kind == "canvas" ? "canvas_click {button:\"right\"} right-clicks in the 3D view" : "A web page takes no right-click",
                          {{"code", "unsupported"}});
    if (holds_secret(w))
        throw ToolFailure("That field holds a secret: it takes no right-click", {{"code", "unsupported"}});
    if (const std::string option = option_key_of(w); !option.empty())
        refuse_refused_field(option);
    const bool scrolled = bring_into_view(w);
    json       reply{{"queued", true}, {"clicked", label_of(w)}, {"kind", kind}, {"button", "right"}};
    if (scrolled)
        reply["scrolled"] = true;
    const wxWeakRef<wxWindow> weak(w);
    wxGetApp().CallAfter([this, weak] {
        wxWindow* still = weak.get();
        if (m_modals.held() || !still_usable(still))
            return;
        const wxSize  size = still->GetClientSize();
        const wxPoint at(size.x / 2, size.y / 2);
        bool          handled = false;
        if (!send_mouse_click(still, at, true, m_modals, &handled) || handled)
            return;
        // As the system does with a right button nobody took: it asks for the context menu, here and in the windows above.
        wxContextMenuEvent menu(wxEVT_CONTEXT_MENU, still->GetId(), still->ClientToScreen(at));
        menu.SetEventObject(still);
        still->GetEventHandler()->ProcessEvent(menu);
    });
    return reply;
}

// ---- the wheel and keys -----------------------------------------------------------------------

std::optional<std::pair<GLCanvas3D*, unsigned>> UiInspector::imgui_target(const std::string& ref) const
{
    std::string           err;
    const UiTarget* const t = m_refs.resolve(ref, m_ui_generation(), err);
    if (t == nullptr || t->kind != UiTarget::Kind::ImGuiItem || t->window.get() == nullptr)
        return std::nullopt;
    return std::make_pair(t->canvas, t->imgui_id);
}

namespace {

std::pair<wxWindow*, wxTextEntry*> text_field(wxWindow* w);

// A field of a secret, or of a setting that is not changed from here, takes neither the wheel nor a key: either may
// change its value.
void refuse_input_to(wxWindow* w)
{
    refuse_person_only(w);
    // An editable combo's own text hides from holds_secret(): judged by what it is called.
    const wxString tip = w->GetToolTipText().BeforeFirst(wxUniChar(10));
    if (holds_secret(w) || (dynamic_cast<wxItemContainer*>(w) != nullptr &&
                            secret_by_name(row_label(w) + " " + into_u8(w->GetLabel()) + " " + into_u8(tip), option_key_of(w))))
        throw ToolFailure("That field holds a secret: it takes no key and no wheel", {{"code", "unsupported"}});
    if (const std::string option = option_key_of(w); !option.empty())
        refuse_refused_field(option);
}

// The part of `w` its windows above let through, in screen coordinates.
wxRect visible_part(wxWindow* w)
{
    wxRect part = w->GetScreenRect();
    if (ends_clipping(w))
        return part;
    for (wxWindow* p = w->GetParent(); p != nullptr; p = p->GetParent()) {
        part.Intersect(wxRect(p->ClientToScreen(wxPoint(0, 0)), p->GetClientSize()));
        if (ends_clipping(p))
            break;
    }
    return part;
}

// The innermost window at `at` in `w`: the one the pointer would be over.
wxWindow* innermost_at(wxWindow* w, const wxPoint& at)
{
    for (bool deeper = true; deeper;) {
        deeper = false;
        for (wxWindow* child : w->GetChildren())
            if (child->IsShown() && !ends_clipping(child) && !skipped_by_walks(child) && child->GetScreenRect().Contains(at)) {
                w      = child;
                deeper = true;
                break;
            }
    }
    return w;
}

// Tells the waiting call once the input and everything it set off has run.
struct Finished
{
    SentInput& sent;
    ~Finished() { sent.done = true; }
};

struct ScrollPlace
{
    wxWeakRef<wxWindow> window;
    std::string         cls;
    int                 x = 0, y = 0;
};

std::pair<int, int> scroll_place_of(wxWindow* w)
{
    if (const auto* list = dynamic_cast<const ::DropDown*>(w))
        return {0, list->GetScrollPlace().offset};
    if (wxScrollHelperBase* scroller = scroller_of(w)) {
        const wxPoint start = scroller->GetViewStart();
        return {start.x, start.y};
    }
    return {w->GetScrollPos(wxHORIZONTAL), w->GetScrollPos(wxVERTICAL)};
}

// Where `w` and the windows above it are scrolled to.
std::vector<ScrollPlace> scroll_places(wxWindow* w)
{
    std::vector<ScrollPlace> out;
    for (; w != nullptr; w = w->GetParent()) {
        const auto [x, y] = scroll_place_of(w);
        out.push_back({wxWeakRef<wxWindow>(w), short_class(w), x, y});
        if (ends_clipping(w))
            break;
    }
    return out;
}

json moved_places(const std::vector<ScrollPlace>& before)
{
    json out = json::array();
    for (const ScrollPlace& place : before)
        if (wxWindow* w = place.window.get()) {
            const auto [x, y] = scroll_place_of(w);
            if (x != place.x || y != place.y)
                out.push_back({{"class", place.cls}, {"before", {place.x, place.y}}, {"after", {x, y}}});
        }
    return out;
}

void send_one_notch(wxWindow* w, const wxPoint& at, int notch)
{
#ifdef __WXMSW__
    // The system's own message to our own window, so what no handler takes goes on to the windows above.
    ::SendMessage(static_cast<HWND>(w->GetHWND()), WM_MOUSEWHEEL, MAKEWPARAM(0, WORD(short(notch * WHEEL_DELTA))), MAKELPARAM(at.x, at.y));
#else
    for (; w != nullptr; w = w->GetParent()) {
        const wxPoint here = w->ScreenToClient(at);
        wxMouseEvent  event(wxEVT_MOUSEWHEEL);
        event.SetEventObject(w);
        event.SetId(w->GetId());
        event.m_x              = here.x;
        event.m_y              = here.y;
        event.m_wheelAxis      = wxMOUSE_WHEEL_VERTICAL;
        event.m_wheelDelta     = 120;
        event.m_wheelRotation  = notch * 120;
        event.m_linesPerAction = 3;
        if (w->HandleWindowEvent(event) || ends_clipping(w))
            break;
    }
#endif
}

// The selected rows of a list, by their labels from the top.
json selected_rows(wxWindow* list)
{
    json out = json::array();
    for (const ListRow& row : list_rows(list))
        if (row.selected && out.size() < 20)
            out.push_back(joined(row.path, " > "));
    return out;
}

// The window a key for `w` goes to, and the kind widget_key_refusal() judges it by. No window for a control whose keys
// the system handles itself: an event made here would do nothing there.
std::pair<wxWindow*, std::string> key_target(wxWindow* w)
{
    if (dynamic_cast<::ComboBox*>(w) != nullptr)
        return {w, "combo"};
    if (dynamic_cast<::TabCtrl*>(w) != nullptr)
        return {w, "selector"};
    if (dynamic_cast<CustomViewTree*>(w) != nullptr)
        return {w, "check_tree"};
    if (auto* spin = dynamic_cast<::SpinInput*>(w))
        return {spin->GetTextCtrl(), "spin"};
    if (dynamic_cast<::TextInput*>(w) != nullptr || dynamic_cast<wxTextCtrl*>(w) != nullptr)
        return {text_field(w).first, "text"};
#ifdef __WXMSW__ // the list wx draws itself
    if (auto* list = dynamic_cast<wxDataViewCtrl*>(w))
        return {list->GetMainWindow(), dynamic_cast<ObjectList*>(w) != nullptr ? "object_list" : "list"};
#endif
    return {nullptr, kind_of(w).empty() ? std::string("panel") : kind_of(w)};
}

// The row an arrow would pick in a combo box when a person's pick alone may choose it (a preset list's rows that start
// the setup wizard), else "".
std::string blocked_step(wxWindow* w, const KeyPress& key)
{
    auto* combo = dynamic_cast<::ComboBox*>(w);
    if (combo == nullptr)
        return {};
    const bool back = key.name == "up" || key.name == "left";
    if (!back && key.name != "down" && key.name != "right")
        return {};
    const std::optional<Choices> rows = choices_of(w);
    if (!rows)
        return {};
    const int step = back ? -1 : 1;
    int       n    = combo->GetSelection() + step;
    while (n >= 0 && n < int(rows->labels.size()) && combo->IsItemDisabled(unsigned(n)))
        n += step;
    return n >= 0 && n < int(rows->labels.size()) && rows->blocked[std::size_t(n)] ? rows->labels[std::size_t(n)] : std::string();
}

bool send_key_event(wxWindow* w, wxEventType type, const KeyPress& key)
{
    wxKeyEvent event(type);
    event.SetEventObject(w);
    event.SetId(w->GetId());
    event.m_keyCode = type == wxEVT_CHAR ? key.ch : key.code;
    event.m_uniChar = wxChar(type == wxEVT_CHAR ? key.unicode : 0);
    event.SetShiftDown(key.shift);
    return w->GetEventHandler()->ProcessEvent(event);
}

} // namespace

json UiInspector::turn_wheel(const std::string& ref, int notches, const std::shared_ptr<SentInput>& sent)
{
    const UiTarget& t = input_target(ref);
    if (t.kind == UiTarget::Kind::ImGuiItem || t.kind == UiTarget::Kind::MenuItem)
        throw ToolFailure("widget_click turns the wheel over a control; canvas_click {at, button:\"wheel\"} does in the 3D view",
                          {{"code", "unsupported"}});
    wxWindow* const w        = usable_window(t, true);
    const bool      scrolled = bring_into_view(w);
    const wxRect    part     = visible_part(w);
    if (part.IsEmpty())
        throw ToolFailure("That element has no visible part", {{"code", "not_shown"}});
    const wxPoint   at(part.x + part.width / 2, part.y + part.height / 2);
    wxWindow* const over = innermost_at(w, at);
    for (wxWindow* x = over; x != nullptr; x = x->GetParent()) {
        const std::string kind = kind_of(x);
        if (kind == "canvas" || kind == "webview")
            throw ToolFailure(kind == "canvas" ? "canvas_click {at, button:\"wheel\"} turns the wheel in the 3D view" : "web_scroll scrolls a web page",
                              {{"code", "unsupported"}});
        refuse_input_to(x);
        if (x == w)
            break;
    }
    // A combo box around the field that is under the pointer is a parent the wheel may reach.
    for (wxWindow* x = w->GetParent(); x != nullptr && !ends_clipping(x); x = x->GetParent())
        if (dynamic_cast<::TextInput*>(x) != nullptr || dynamic_cast<::SpinInput*>(x) != nullptr)
            refuse_input_to(x);

    json reply{{"wheel_over", label_of(w)}, {"kind", kind_of(w)}, {"class", short_class(over)}, {"notches", notches}};
    if (scrolled)
        reply["scrolled_into_view"] = true;
    const wxWeakRef<wxWindow> weak(w), weak_over(over);
    wxGetApp().CallAfter([this, weak, weak_over, at, notches, sent] {
        const Finished  finished{*sent};
        wxWindow* const still = weak.get();
        if (m_modals.held() || !still_usable(still, true) || weak_over.get() == nullptr ||
            (m_modals.top() != nullptr && owning_window(still) != m_modals.top())) {
            sent->result["stopped"] = "the control changed or a dialog opened before the wheel turned";
            return;
        }
        const std::uint64_t            dialogs = m_modals.opened();
        const std::vector<ScrollPlace> places  = scroll_places(weak_over.get());
        const std::string              value   = value_of(still);
        const bool                     popup   = [still] {
            wxWindow* top = still;
            while (top != nullptr && !ends_clipping(top))
                top = top->GetParent();
            return dynamic_cast<wxPopupWindow*>(top) != nullptr && dynamic_cast<::DropDown*>(top) == nullptr;
        }();
        for (int i = 0; i < std::abs(notches); ++i) {
            if (weak_over.get() == nullptr || m_modals.opened() != dialogs) {
                sent->result["stopped"] = "a dialog opened or the control went after " + std::to_string(i) + " notches";
                break;
            }
            send_one_notch(weak_over.get(), at, notches > 0 ? 1 : -1);
        }
        sent->result["scrolled"] = moved_places(places);
        if (wxWindow* now = weak.get()) {
            const std::string after = value_of(now);
            if (!after.empty() || !value.empty())
                sent->result["value_before"] = value, sent->result["value"] = after;
            sent->result["moved"] = !sent->result["scrolled"].empty() || after != value;
            if (popup && sent->result["moved"] == false) {
                sent->result.erase("moved");
                sent->result["note"] = "This popup does not say where it is scrolled to: compare screenshots";
            }
        }
    });
    return reply;
}

json UiInspector::press_key(const std::string& ref, const KeyPress& key, int repeat, const std::shared_ptr<SentInput>& sent)
{
    const UiTarget& t = input_target(ref);
    if (t.kind == UiTarget::Kind::ImGuiItem)
        throw ToolFailure("canvas_key presses a key in the 3D view", {{"code", "unsupported"}});
    if ((t.kind != UiTarget::Kind::Window && t.kind != UiTarget::Kind::Row) || t.page >= 0)
        throw ToolFailure("No key is pressed on a menu item, tab, toolbar button or drawn part: widget_click clicks them", {{"code", "unsupported"}});
    wxWindow* const w                = usable_window(t);
    const std::string shown_kind     = kind_of(w);
    if (shown_kind == "canvas" || shown_kind == "webview")
        throw ToolFailure(shown_kind == "canvas" ? "canvas_key presses a key in the 3D view" : "No key is pressed in a web page: web_set and web_click work there",
                          {{"code", "unsupported"}});
    const auto [target, kind] = key_target(w);
    std::string code;
    if (const std::string why = widget_key_refusal(target != nullptr ? kind : shown_kind.empty() ? "panel" : shown_kind, key, code); !why.empty())
        throw ToolFailure(why, {{"code", code}, {"class", short_class(w)}});
    if (target == nullptr)
        throw ToolFailure("The keys of this " + kind + " (" + short_class(w) + ") are the system's own: widget_set gives it a value",
                          {{"code", "unsupported"}, {"class", short_class(w)}});
    refuse_input_to(w);
    if (target != w)
        refuse_input_to(target);
    // The open list's highlighted row may be one that starts the setup wizard.
    if (auto* preset = dynamic_cast<PresetComboBox*>(target); preset != nullptr && preset->is_drop_down() && (key.name == "enter" || key.name == "space"))
        throw ToolFailure("widget_set picks a row of a preset list", {{"code", "unsupported"}});
    if (const std::string row = blocked_step(target, key); !row.empty())
        throw ToolFailure("The next row is \"" + row + "\", which is no choice here", {{"code", "refused_row"}, {"row", row}});

    const bool scrolled = bring_into_view(w);
    json       reply{{"key", key.name}, {"on", label_of(w)}, {"kind", shown_kind}, {"class", short_class(w)}};
    if (scrolled)
        reply["scrolled_into_view"] = true;
    const wxWeakRef<wxWindow> weak(w), weak_target(target);
    wxGetApp().CallAfter([this, weak, weak_target, key, repeat, sent] {
        const Finished  finished{*sent};
        wxWindow* const still = weak.get();
        if (m_modals.held() || !still_usable(still) || weak_target.get() == nullptr ||
            (m_modals.top() != nullptr && owning_window(still) != m_modals.top())) {
            sent->result["stopped"] = "the control changed or a dialog opened before the key was pressed";
            return;
        }
        const std::uint64_t dialogs = m_modals.opened();
        const bool          rows    = is_row_list(still);
        const json          before  = rows ? selected_rows(still) : json(value_of(still));
        bool                taken   = false;
        int                 presses = 0;
        for (; presses < repeat; ++presses) {
            if (weak_target.get() == nullptr || !weak_target->IsEnabled() || m_modals.opened() != dialogs) {
                sent->result["stopped"] = "a dialog opened or the control went";
                break;
            }
            if (const std::string row = blocked_step(weak_target.get(), key); !row.empty()) {
                sent->result["stopped"] = "the next row is \"" + row + "\", which is no choice here";
                break;
            }
            bool kept = send_key_event(weak_target.get(), wxEVT_KEY_DOWN, key);
            if (!kept && key.ch != 0 && weak_target.get() != nullptr && m_modals.opened() == dialogs)
                kept = send_key_event(weak_target.get(), wxEVT_CHAR, key);
            taken = taken || kept;
        }
        if (weak_target.get() != nullptr && m_modals.opened() == dialogs)
            send_key_event(weak_target.get(), wxEVT_KEY_UP, key);
        sent->result["presses"] = presses;
        sent->result["taken"]   = taken; // false: no handler of the control uses this key
        if (wxWindow* now = weak.get()) {
            sent->result[rows ? "selected_before" : "value_before"] = before;
            sent->result[rows ? "selected" : "value"]               = rows ? selected_rows(now) : json(value_of(now));
            if (auto* combo = dynamic_cast<::ComboBox*>(weak_target.get()))
                sent->result["list_open"] = combo->is_drop_down();
        }
    });
    return reply;
}

json UiInspector::take_focus(const std::string& ref, const std::shared_ptr<SentInput>& sent)
{
    const UiTarget& t = input_target(ref);
    if (t.kind != UiTarget::Kind::Window || t.page >= 0)
        throw ToolFailure("The focus goes to a control: a button, a field, a list ...", {{"code", "unsupported"}});
    wxWindow* const   w    = usable_window(t);
    const std::string kind = kind_of(w);
    if (kind.empty() || kind == "canvas" || kind == "webview" || kind == "popup" || dynamic_cast<wxTopLevelWindow*>(w) != nullptr)
        throw ToolFailure("The focus goes to a control: a button, a field, a list ...", {{"code", "unsupported"}, {"class", short_class(w)}});
    refuse_input_to(w);
    wxWindow* const target = focus_window(w);
    if (!target->IsFocusable())
        throw ToolFailure("This " + kind + " (" + short_class(w) + ") takes no keyboard focus", {{"code", "unsupported"}, {"class", short_class(w)}});

    const bool scrolled = bring_into_view(w);
    json       reply{{"focus", label_of(w)}, {"kind", kind}, {"class", short_class(w)}};
    if (scrolled)
        reply["scrolled_into_view"] = true;
    const wxWeakRef<wxWindow> weak(w);
    wxGetApp().CallAfter([this, weak, sent] {
        const Finished  finished{*sent};
        wxWindow* const still = weak.get();
        if (m_modals.held() || !still_usable(still) || (m_modals.top() != nullptr && owning_window(still) != m_modals.top())) {
            sent->result["stopped"] = "the control changed or a dialog opened before the focus moved";
            return;
        }
        focus_window(still)->SetFocus();
        // The handlers of the field that lost the focus may have done anything, a dialog included.
        wxWindow* const now     = weak.get();
        const bool      focused = now != nullptr && has_focus(now);
        sent->result["focused"] = focused;
        if (wxWindow* other = wxWindow::FindFocus(); !focused && other != nullptr)
            sent->result["focus_on"] = {{"label", label_of(other)}, {"class", short_class(other)}};
    });
    return reply;
}

namespace {

// The topmost window of `w` at a place on the screen: where windows overlap, the one made last is on top.
wxWindow* topmost_at(wxWindow* w, const wxPoint& at)
{
    for (bool deeper = true; deeper;) {
        deeper               = false;
        const auto& children = w->GetChildren();
        for (auto it = children.rbegin(); it != children.rend(); ++it)
            if (wxWindow* child = *it; child->IsShown() && !ends_clipping(child) && !skipped_by_walks(child) && child->GetScreenRect().Contains(at)) {
                w      = child;
                deeper = true;
                break;
            }
    }
    return w;
}

void send_drag_event(wxWindow* w, wxEventType type, const wxPoint& screen, const DragCall& call)
{
    wxMouseEvent  event(type);
    const wxPoint at = w->ScreenToClient(screen);
    event.SetEventObject(w);
    event.SetId(w->GetId());
    event.m_x           = at.x;
    event.m_y           = at.y;
    event.m_leftDown    = type != wxEVT_LEFT_UP;
    event.m_shiftDown   = call.shift;
    event.m_controlDown = call.ctrl;
    event.m_altDown     = call.alt;
    w->GetEventHandler()->ProcessEvent(event);
}

} // namespace

json UiInspector::drag(const DragCall& call, const std::shared_ptr<SentInput>& sent)
{
    wxWindow* const main = wxGetApp().mainframe;
    if (main == nullptr)
        throw ToolFailure("There is no main window", {{"code", "not_shown"}});
    const auto on_screen = [this, main](const DragPlace& place) {
        if (place.ref.empty())
            return main->ClientToScreen(wxPoint(place.x, place.y));
        const UiTarget& t = input_target(place.ref);
        if (t.kind != UiTarget::Kind::Window || t.page >= 0)
            throw ToolFailure("widget_drag goes from and to windows and controls; give x and y for a place in between", {{"code", "unsupported"}});
        const wxRect rect = usable_window(t, true)->GetScreenRect();
        return wxPoint(rect.x + int(place.across * std::max(0, rect.width - 1)), rect.y + int(place.down * std::max(0, rect.height - 1)));
    };

    wxWindow* pressed = nullptr;
    wxPoint   start   = m_drag_at;
    if (call.from) {
        if (m_drag_window.get() != nullptr)
            throw ToolFailure("The button is still down from a drag with hold: leave out `from` to go on with it", {{"code", "button_held"}});
        start   = on_screen(*call.from);
        pressed = topmost_at(call.from->ref.empty() ? main : usable_window(input_target(call.from->ref)), start);
        for (wxWindow* x = pressed; x != nullptr && !ends_clipping(x); x = x->GetParent()) {
            const std::string kind = kind_of(x);
            if (kind == "canvas" || kind == "webview")
                throw ToolFailure(kind == "canvas" ? "canvas_drag drags in the 3D view" : "A web page takes no drag", {{"code", "unsupported"}});
        }
        if (hidden_from_automation(pressed))
            throw ToolFailure("That element is hidden from automation", {{"code", "hidden"}});
        if (!still_usable(pressed))
            throw ToolFailure("What is at that place is not shown or is disabled", {{"code", "not_shown"}});
        refuse_input_to(pressed);
    } else if ((pressed = m_drag_window.get()) == nullptr)
        throw ToolFailure("No drag was left with hold: give `from`", {{"code", "nothing_held"}});
    const wxPoint end = on_screen(call.to);

    json reply{{"pressed_on", {{"label", label_of(pressed)}, {"class", short_class(pressed)}, {"name", into_u8(pressed->GetName())}}}};
    if (call.from)
        m_drag_window = pressed;
    m_drag_at = end;

    // One event per turn of the event loop, as from a real mouse: what one sets off runs before the next.
    const std::uint64_t dialogs = m_modals.opened();
    const auto          step    = std::make_shared<std::function<void(int)>>();
    *step = [this, call, start, end, dialogs, sent, weak_step = std::weak_ptr<std::function<void(int)>>(step)](int i) {
        const auto finish = [this, &sent](const char* why) {
            if (why != nullptr)
                sent->result["stopped"] = why;
            m_drag_window = nullptr;
            sent->done    = true;
        };
        // The window that took the mouse, as the system does it, else the one that was pressed.
        wxWindow* const captured = wxWindow::GetCapture();
        wxWindow* const target   = captured != nullptr ? captured : m_drag_window.get();
        if (target == nullptr)
            return finish("the window went");
        if (m_modals.held() || m_modals.opened() != dialogs)
            return finish("a dialog or a menu opened");
        const wxPoint at(start.x + (end.x - start.x) * i / call.steps, start.y + (end.y - start.y) * i / call.steps);
        if (i == 0) {
            if (call.from)
                send_drag_event(m_drag_window.get(), wxEVT_LEFT_DOWN, at, call);
        } else if (i <= call.steps)
            send_drag_event(target, wxEVT_MOTION, at, call);
        else if (call.hold) {
            sent->result["held"] = true;
            sent->done           = true;
            return;
        } else {
            send_drag_event(target, wxEVT_LEFT_UP, end, call);
            sent->result["released"] = true;
            return finish(nullptr);
        }
        if (const auto next = weak_step.lock())
            wxGetApp().CallAfter([next, i] { (*next)(i + 1); });
    };
    wxGetApp().CallAfter([step] { (*step)(0); });
    return reply;
}

namespace {

// Counts a button's clicks beside its own handlers, which still get them.
struct ClickCount : wxEvtHandler
{
    int  clicks = 0;
    void on_click(wxCommandEvent& event)
    {
        ++clicks;
        event.Skip();
    }
};

} // namespace

json UiInspector::press_then_release(const std::string& ref, const std::shared_ptr<SentInput>& sent)
{
    const UiTarget& t = input_target(ref);
    wxWindow* const w = t.kind == UiTarget::Kind::Window && t.page < 0 ? usable_window(t) : nullptr;
    if (dynamic_cast<::Button*>(w) == nullptr && dynamic_cast<::SideButton*>(w) == nullptr)
        throw ToolFailure("Only a button of the app's own kind is pressed and released apart; button left clicks the others",
                          {{"code", "unsupported"}});

    const bool scrolled = bring_into_view(w);
    json       reply{{"clicked", label_of(w)}, {"kind", kind_of(w)}};
    if (scrolled)
        reply["scrolled"] = true;
    const wxWeakRef<wxWindow> weak(w);
    const auto                send = [](wxWindow* x, wxEventType type) {
        const wxSize size = x->GetSize();
        wxMouseEvent event(type);
        event.SetEventObject(x);
        event.SetId(x->GetId());
        event.m_x        = size.x / 2;
        event.m_y        = size.y / 2;
        event.m_leftDown = type == wxEVT_LEFT_DOWN;
        x->GetEventHandler()->ProcessEvent(event);
    };
    wxGetApp().CallAfter([this, weak, send, sent] {
        wxWindow* const still = weak.get();
        if (m_modals.held() || !still_usable(still) || (m_modals.top() != nullptr && owning_window(still) != m_modals.top())) {
            sent->result["stopped"] = "the button changed or a dialog opened before the press";
            sent->done              = true;
            return;
        }
        const std::uint64_t before = m_modals.opened();
        sent->result["pressed"]    = true;
        const auto count = std::make_shared<ClickCount>();
        still->Bind(wxEVT_BUTTON, &ClickCount::on_click, count.get());
        // The release is queued after the press, so what the press queued (show_error() opens its box so) comes first.
        send(still, wxEVT_LEFT_DOWN);
        wxGetApp().CallAfter([this, weak, send, sent, before, count] {
            const Finished  finished{*sent};
            wxWindow* const now = weak.get();
            // A dialog or menu that came up meanwhile took the release, as it does from a real mouse.
            const bool taken         = m_modals.opened() != before;
            sent->result["released"] = now != nullptr && !taken;
            if (now != nullptr && !taken)
                send(now, wxEVT_LEFT_UP);
            else if (now != nullptr && now->HasCapture())
                now->ReleaseMouse();
            // Asked for after the release: our Button also takes a press it lost to a dialog for a click.
            sent->result["acted"] = count->clicks > 0;
            if (wxWindow* left = weak.get())
                left->Unbind(wxEVT_BUTTON, &ClickCount::on_click, count.get());
        });
    });
    return reply;
}

// ---- set a value ------------------------------------------------------------------------------

namespace {

// Hands a command event with the row's number and text to a handler, as a list does for a pick.
void send_pick_event(wxEvtHandler* handler, wxObject* object, int id, wxEventType type, int index, const wxString& text)
{
    wxCommandEvent event(type, id);
    event.SetEventObject(object);
    event.SetInt(index);
    event.SetString(text);
    handler->ProcessEvent(event);
}

} // namespace

void pick_row(wxWindow* w, int index)
{
    auto* items = dynamic_cast<wxItemContainer*>(w);
    if (items == nullptr || index < 0 || index >= int(items->GetCount()))
        return;
    const wxString text = items->GetString(unsigned(index));
    if (auto* ours = dynamic_cast<::ComboBox*>(w)) {
        // As DropDown::sendDropDownEvent() after a click on a row: the event starts at the drop-down, where some
        // forms listen (Preferences), and the combo box takes the row from it and hands it on to its own handlers.
        DropDown& drop = ours->GetDropDown();
        send_pick_event(drop.GetEventHandler(), &drop, drop.GetId(), wxEVT_COMBOBOX, index, text);
        return;
    }
    items->SetSelection(index);
    // wxComboBox first: on Windows it is a wxChoice as well.
    const wxEventType type = dynamic_cast<wxComboBox*>(w) != nullptr ? wxEVT_COMBOBOX :
                             dynamic_cast<wxChoice*>(w) != nullptr   ? wxEVT_CHOICE :
                             dynamic_cast<wxListBox*>(w) != nullptr  ? wxEVT_LISTBOX : wxEVT_COMBOBOX;
    send_pick_event(w->GetEventHandler(), w, w->GetId(), type, index, text);
}

namespace {

// How widget_set {commit} ends a text: Enter, the field left, both or neither.
struct Commit
{
    bool enter = false, leave = false;
};

// Puts text into a field and commits it as a person does by leaving the field (and, with `enter`, by Enter
// first). Our setting fields store the value when the field loses the focus; the focus itself is not touched:
// the field's own handler gets the event.
void type_text(wxWindow* field, wxTextEntry* entry, const wxString& text, const Commit& commit)
{
    entry->SetValue(text); // sends wxEVT_TEXT
    const wxWeakRef<wxWindow> weak(field);
    if (commit.enter) {
        wxCommandEvent event(wxEVT_TEXT_ENTER, field->GetId());
        event.SetEventObject(field);
        event.SetString(text);
        field->GetEventHandler()->ProcessEvent(event);
        if (weak.get() == nullptr) // Enter closed its window
            return;
    }
    if (!commit.leave)
        return;
    wxFocusEvent lost(wxEVT_KILL_FOCUS, field->GetId());
    lost.SetEventObject(field);
    field->GetEventHandler()->ProcessEvent(lost);
}

// The field text is typed into, and the control it is typed through; null for a control that takes no text.
// A temperature the printer only reports: its text control could be written, but the field takes no click of a person.
bool read_only_temperature(const wxWindow* w)
{
    const auto* temp = dynamic_cast<const ::TempInput*>(w->GetParent());
    return temp != nullptr && temp->IsReadOnly();
}

std::pair<wxWindow*, wxTextEntry*> text_field(wxWindow* w)
{
    if (auto* spin = dynamic_cast<::SpinInput*>(w)) {
        wxTextCtrl* inner = spin->GetTextCtrl();
        return {inner, inner};
    }
    wxTextEntry* entry = text_entry(w);
    wxWindow*    field = dynamic_cast<wxWindow*>(entry);
    if (entry == nullptr || field == nullptr)
        return {nullptr, nullptr};
    return {field, entry};
}

} // namespace

json UiInspector::set_value(const std::string& ref, const json& value, const std::string& commit)
{
    const UiTarget& t = input_target(ref);
    static const char* const kSupported = "a text field, a number field, a checkbox, switch or toggle, a radio button or group, "
                                          "a strip of page tabs, a combo box, a choice, a list box and a slider";
    if (t.kind == UiTarget::Kind::ImGuiItem)
        throw ToolFailure(std::string("widget_set types into an input of the 3D canvas and sets no other ImGui item; canvas_click and canvas_drag work it as a mouse would; it sets ") +
                              kSupported,
                          {{"code", "unsupported"}});
    if (t.kind != UiTarget::Kind::Window || t.page >= 0)
        throw ToolFailure(std::string("widget_set sets no menu item, tab, toolbar button or list row (widget_click clicks the first two); it sets ") +
                              kSupported,
                          {{"code", "unsupported"}});
    wxWindow* w = usable_window(t);
    if (commit != "focus" && commit != "enter" && commit != "enter_stay" && commit != "none")
        throw ToolFailure("commit is focus (default), enter, enter_stay or none", {{"code", "invalid_arguments"}});
    const Commit how{commit == "enter" || commit == "enter_stay", commit == "focus" || commit == "enter"};

    const std::string kind = kind_of(w).empty() ? std::string("panel") : kind_of(w);
    const auto        unsupported = [&](const std::string& why) {
        return ToolFailure(why, {{"code", "unsupported"}, {"class", short_class(w)}, {"kind", kind}});
    };
    const wxWeakRef<wxWindow> weak(w);
    json                      reply{{"queued", true}, {"set", label_of(w)}, {"kind", kind}, {"class", short_class(w)}};
    if (const std::string option = option_key_of(w); !option.empty()) {
        refuse_refused_field(option); // every path below: checkbox, radio, spin, slider, combo (rows or free text), text
        reply["option"] = option;
    }
    std::function<void(wxWindow*)> action;

    if (const int checked = checked_of(w); checked >= 0) {
        // A checkbox, switch, toggle or radio button.
        const std::optional<bool> want = wanted_checked(value);
        if (!want)
            throw ToolFailure("Give true or false for a " + kind, {{"code", "invalid_arguments"}});
        reply["checked_before"] = checked == 1;
        reply["checked"]        = *want;
        if (auto* radio = dynamic_cast<wxRadioButton*>(w)) {
            if (!*want && checked == 1)
                throw ToolFailure("A radio button is unset by setting another one of its group", {{"code", "invalid_arguments"}});
            action = [](wxWindow* x) {
                static_cast<wxRadioButton*>(x)->SetValue(true);
                send_command(x, wxEVT_RADIOBUTTON, 1);
            };
            (void) radio;
        } else {
            action = click_action(w, m_modals); // the toggle a click is
            if (!action)
                throw unsupported("widget_set does not set a " + kind + " with three states (" + short_class(w) + ")");
        }
        if ((checked == 1) == *want) {
            reply["queued"]  = false; // as asked already: nothing is sent, as nothing is clicked
            reply["changed"] = false;
            return reply;
        }
    } else if (dynamic_cast<::RadioGroup*>(w) != nullptr || dynamic_cast<::TabCtrl*>(w) != nullptr) {
        const std::optional<SelectorChoices> choices = selector_choices(w);
        const OptionPick                     pick    = pick_option(choices ? choices->options : std::vector<std::string>(), value);
        if (pick.index < 0)
            throw ToolFailure(pick.error, {{"code", "invalid_arguments"}, {"options", pick.details["options"]}});
        reply["index"]    = pick.index;
        reply["selected"] = choices->options[std::size_t(pick.index)];
        if (choices->selected >= 0 && choices->selected < int(choices->options.size())) {
            reply["index_before"] = choices->selected;
            reply["value_before"] = choices->options[std::size_t(choices->selected)];
        }
        const int index = pick.index;
        action = [index](wxWindow* x) {
            if (auto* g = dynamic_cast<::RadioGroup*>(x))
                g->SetSelection(index, false); // sends the group's own event; the focus stays where it is
            else if (auto* tabs = dynamic_cast<::TabCtrl*>(x); tabs != nullptr && index < int(tabs->GetCount()))
                tabs->SelectItem(index); // a settings page
        };
    } else if (auto* spin_ours = dynamic_cast<::SpinInput*>(w)) {
        const std::optional<std::string> text = wanted_text(value);
        long                             number = 0;
        if (!text || !from_u8(*text).ToCLong(&number))
            throw ToolFailure("Give a whole number for a " + kind, {{"code", "invalid_arguments"}});
        reply["value_before"] = spin_ours->GetValue();
        reply["value"]        = number;
        const wxString typed = wxString::Format("%ld", number);
        action = [typed, how](wxWindow* x) {
            // Typed into the number field and committed there: SpinInput reads its text when the field is left.
            if (const auto [field, entry] = text_field(x); field != nullptr)
                type_text(field, entry, typed, how);
        };
    } else if (auto* spin = dynamic_cast<wxSpinCtrl*>(w)) {
        const std::optional<std::string> text = wanted_text(value);
        long                             number = 0;
        if (!text || !from_u8(*text).ToCLong(&number))
            throw ToolFailure("Give a whole number for a " + kind, {{"code", "invalid_arguments"}});
        reply["value_before"] = spin->GetValue();
        reply["value"]        = number;
        action = [number](wxWindow* x) {
            auto* s = static_cast<wxSpinCtrl*>(x);
            s->SetValue(int(number));
            wxSpinEvent event(wxEVT_SPINCTRL, x->GetId());
            event.SetEventObject(x);
            event.SetPosition(s->GetValue());
            x->GetEventHandler()->ProcessEvent(event);
        };
    } else if (auto* slider = dynamic_cast<wxSlider*>(w)) {
        const std::optional<std::string> text = wanted_text(value);
        long                             number = 0;
        if (!text || !from_u8(*text).ToCLong(&number))
            throw ToolFailure("Give a whole number for a " + kind, {{"code", "invalid_arguments"}});
        reply["value_before"] = slider->GetValue();
        reply["value"]        = number;
        action = [number](wxWindow* x) {
            auto* s = static_cast<wxSlider*>(x);
            s->SetValue(int(number));
            send_command(x, wxEVT_SLIDER, s->GetValue());
        };
    } else if (auto* real = dynamic_cast<wxSpinCtrlDouble*>(w)) {
        const std::optional<std::string> text = wanted_text(value);
        double                           number = 0.;
        if (!text || !from_u8(*text).ToCDouble(&number))
            throw ToolFailure("Give a number for a " + kind, {{"code", "invalid_arguments"}});
        reply["value_before"] = real->GetValue();
        reply["value"]        = number;
        action = [number](wxWindow* x) {
            auto* spin = static_cast<wxSpinCtrlDouble*>(x);
            spin->SetValue(number);
            wxSpinDoubleEvent event(wxEVT_SPINCTRLDOUBLE, x->GetId(), spin->GetValue());
            event.SetEventObject(x);
            x->GetEventHandler()->ProcessEvent(event);
        };
    } else if (const std::optional<Choices> choices = choices_of(w)) {
        // A combo box, a choice, a list box: one of its rows, by label or index. An editable combo also takes
        // free text that is not a row (secrets stay refused).
        const OptionPick pick = pick_option(choices->labels, value, choices->blocked);
        if (pick.index >= 0) {
            const std::string label = choices->labels[std::size_t(pick.index)];
            reply["index"]    = pick.index;
            reply["selected"] = label;
            if (choices->selected >= 0 && choices->selected < int(choices->labels.size())) {
                reply["index_before"] = choices->selected;
                reply["value_before"] = choices->labels[std::size_t(choices->selected)];
            }
            const int index = pick.index;
            action = [index, label](wxWindow* x) {
                // The list may have been filled anew since the reply: the row must still be the one asked for.
                const std::optional<Choices> now = choices_of(x);
                if (now && index < int(now->labels.size()) && now->labels[std::size_t(index)] == label && !now->blocked[std::size_t(index)])
                    pick_row(x, index);
            };
        } else {
            const auto editable = [](wxWindow* x) -> bool {
                if (auto* ours = dynamic_cast<::ComboBox*>(x)) {
                    wxTextCtrl* tc = ours->GetTextCtrl();
                    return tc != nullptr && tc->IsShown() && tc->IsEditable();
                }
                if (auto* cb = dynamic_cast<wxComboBox*>(x))
                    return cb->IsEditable();
                return false;
            };
            if (!editable(w)) {
                json details{{"code", "invalid_arguments"}, {"options", pick.details["options"]}};
                if (pick.details.contains("omitted"))
                    details["omitted"] = pick.details["omitted"];
                throw ToolFailure(pick.error + " (a combo box takes one of its rows; text of one's own is not typed into a read-only one)",
                                  details);
            }
            // Name-based secrets: ComboBox hides text_entry(), so holds_secret() alone misses access-code combos.
            {
                wxString tip = w->GetToolTipText().BeforeFirst(wxUniChar(10));
                if (holds_secret(w) ||
                    secret_by_name(row_label(w) + " " + into_u8(w->GetLabel()) + " " + into_u8(tip), option_key_of(w)))
                    throw unsupported("That field holds a secret (a password, an access code, a key): widget_set types none");
            }
            const std::optional<std::string> text = wanted_text(value);
            if (!text)
                throw ToolFailure("Give a string or a number for an editable combo", {{"code", "invalid_arguments"}});
            if (choices->selected >= 0 && choices->selected < int(choices->labels.size())) {
                reply["index_before"] = choices->selected;
                reply["value_before"] = choices->labels[std::size_t(choices->selected)];
            } else
                reply["value_before"] = value_of(w);
            reply["value"]  = *text;
            reply["commit"] = commit;
            reply["typed"]  = true; // free text, not a row pick
            const wxString typed = from_u8(*text);
            action = [typed, how](wxWindow* x) {
                if (auto* ours = dynamic_cast<::ComboBox*>(x)) {
                    if (wxTextCtrl* tc = ours->GetTextCtrl(); tc != nullptr && tc->IsShown() && tc->IsEditable()) {
                        type_text(tc, tc, typed, how);
                        ours->SetValue(typed);
                    }
                } else if (auto* cb = dynamic_cast<wxComboBox*>(x); cb != nullptr && cb->IsEditable())
                    type_text(cb, cb, typed, how);
            };
        }
    } else if (const auto [field, entry] = text_field(w); field != nullptr) {
        if (holds_secret(w))
            throw unsupported("That field holds a secret (a password, an access code, a key): widget_set types none");
        if (!entry->IsEditable() || read_only_temperature(field))
            throw ToolFailure("That field is read-only", {{"code", "read_only"}});
        const std::optional<std::string> text = wanted_text(value);
        if (!text)
            throw ToolFailure("Give a string or a number for a text field", {{"code", "invalid_arguments"}});
        reply["value_before"] = into_u8(entry->GetValue());
        reply["value"]        = *text;
        reply["commit"]       = commit;
        const wxString typed = from_u8(*text);
        action = [typed, how](wxWindow* x) {
            if (const auto [f, e] = text_field(x); f != nullptr && e->IsEditable())
                type_text(f, e, typed, how);
        };
    } else
        throw unsupported("widget_set does not set a " + kind + " (" + short_class(w) + "); it sets " + kSupported);

    if (bring_into_view(w))
        reply["scrolled"] = true;
    // Queued, as a click is: a change may open a dialog (a preset switch asks about unsaved changes, a field
    // refuses a value), and a dialog that waits must not hold the reply.
    wxGetApp().CallAfter([this, weak, action] {
        wxWindow* still = weak.get();
        if (m_modals.held() || !still_usable(still))
            return;
        if (wxDialog* modal = m_modals.top(); modal != nullptr && owning_window(still) != modal)
            return; // a dialog opened between the reply and this
        action(still);
    });
    return reply;
}

// ---- menus ------------------------------------------------------------------------------------

void update_menu_ui(wxMenu& menu, wxWindow& frame)
{
    // A submenu opens from its parent, whose opening already ran the handlers of the whole tree.
    menu_root(menu).UpdateUI(frame.GetEventHandler());
}

bool menu_item_reachable(const wxMenuItem& item)
{
    if (!item.IsEnabled())
        return false;
    const wxMenu* menu = item.GetMenu();
    for (const wxMenu* parent = menu->GetParent(); parent != nullptr; menu = parent, parent = parent->GetParent())
        for (const wxMenuItem* entry : parent->GetMenuItems())
            if (entry->GetSubMenu() == menu && !entry->IsEnabled())
                return false;
    if (const wxMenuBar* bar = menu->GetMenuBar())
        for (size_t i = 0; i < bar->GetMenuCount(); ++i)
            if (bar->GetMenu(i) == menu)
                return bar->IsEnabledTop(i);
    return true;
}

}}} // namespace Slic3r::GUI::Mcp
