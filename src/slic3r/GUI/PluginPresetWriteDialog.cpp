// The GUI side of plugin preset writes (plugin/PluginPresetWriteApi.hpp): the consent question, the
// target binding through the normal preset selection (Tab::select_preset and the sidebar's filament
// slot path), the batch applied with Tab::load_config() like the support sets and "Use Bambu
// defaults" (the preset shows modified with revert arrows; nothing is saved), and one summarising
// notification per burst. Only built with EDGE_PYTHON_PLUGINS. Every rule (which keys, which values,
// who may) is decided before these run.

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "NotificationManager.hpp"
#include "Plater.hpp"
#include "PresetComboBoxes.hpp"
#include "Tab.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/StateColor.hpp"

#include <libslic3r/AppConfig.hpp>
#include <libslic3r/PresetBundle.hpp>
#include <libslic3r/format.hpp>

#include <slic3r/plugin/PluginPresetWriteApi.hpp>
#include <slic3r/plugin/host/PluginHostUiMarshal.hpp>

#include <boost/log/trivial.hpp>

#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/timer.h>

#include <map>
#include <memory>
#include <set>

namespace Slic3r {
namespace GUI {

namespace {

namespace pp = plugin_preset;

Preset::Type type_of(pp::Category c)
{
    switch (c) {
    case pp::Category::Filament: return Preset::TYPE_FILAMENT;
    case pp::Category::Printer: return Preset::TYPE_PRINTER;
    case pp::Category::Process: break;
    }
    return Preset::TYPE_PRINT;
}

wxString category_label(pp::Category c)
{
    switch (c) {
    case pp::Category::Filament: return _L("filament");
    case pp::Category::Printer: return _L("printer");
    case pp::Category::Process: break;
    }
    return _L("process");
}

// "Change your presets?": Allow / Don't allow (the default, focused), and an unticked "Always allow
// this plugin to change presets" box. Same frame as the link and import questions.
class PluginPresetDialog : public MsgDialog
{
public:
    explicit PluginPresetDialog(wxWindow* parent, const pp::WriteQuestion& q)
        : MsgDialog(parent, _L("A plugin wants to change your presets"), wxEmptyString, wxYES_NO | wxICON_WARNING)
    {
        wxString what = wxString::Format(_L("The plugin \"%s\" wants to change settings of your %s preset"), from_u8(q.plugin_name),
                                         category_label(q.category));
        if (q.slot_number > 0)
            what += wxString::Format(_L(" for filament slot %d"), q.slot_number);
        what += ".";
        if (!q.switch_to.empty())
            what += "\n" + wxString::Format(_L("It also wants to select \"%s\" for it. If the current preset has unsaved changes, "
                                               "EdgeSlicer asks you about them first."),
                                            from_u8(q.switch_to));
        auto* head = new wxStaticText(this, wxID_ANY, what);
        head->SetFont(::Label::Body_13);
        head->Wrap(FromDIP(460));
        content_sizer->Add(head, 0, wxBOTTOM, FromDIP(8));

        if (!q.values.empty()) {
            // The exact changes (shortened only after a dozen), for a question at commit time.
            wxString list;
            size_t   shown = 0;
            for (const auto& [key, value] : q.values) {
                if (shown++ == 12) {
                    list += wxString::Format(_L("... and %d more"), int(q.values.size() - 12));
                    break;
                }
                std::string v = value.size() > 60 ? value.substr(0, 57) + "..." : value;
                list += from_u8(key) + " = " + from_u8(v) + "\n";
            }
            auto* changes = new wxStaticText(this, wxID_ANY, list);
            changes->SetFont(GUI::wxGetApp().code_font());
            content_sizer->Add(changes, 0, wxBOTTOM | wxLEFT, FromDIP(8));
        }

        auto* note = new wxStaticText(this, wxID_ANY,
                                      _L("Nothing is saved: the preset shows as modified, and you can save or discard the changes as "
                                         "usual. Allow covers this plugin for the next two minutes."));
        note->SetFont(::Label::Body_13);
        note->Wrap(FromDIP(460));
        content_sizer->Add(note, 0, wxBOTTOM, FromDIP(10));

        const wxString tip = _L("This plugin changes presets without this question until you turn it off on the plugin's card in "
                                "Home > Plugins. A new version of the plugin asks again.");
        m_always           = new ::CheckBox(this);
        m_always->SetValue(false);
        m_always->SetToolTip(tip);
        auto* label = new wxStaticText(this, wxID_ANY, _L("Always allow this plugin to change presets"));
        label->SetFont(::Label::Body_13);
        label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
        label->SetToolTip(tip);
        label->SetCursor(wxCursor(wxCURSOR_HAND));
        label->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent&) { m_always->SetValue(!m_always->GetValue()); });
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(m_always, 0, wxALIGN_CENTER_VERTICAL);
        row->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
        content_sizer->Add(row, 0, wxTOP | wxBOTTOM, FromDIP(2));
        content_sizer->AddSpacer(FromDIP(8));

        SetButtonLabel(wxID_YES, _L("Allow"));
        SetButtonLabel(wxID_NO, _L("Don't allow"), /*set_focus=*/true);
        GetSizer()->SetSizeHints(this);
        Layout();
        finalize();
    }

    bool always() const { return m_always != nullptr && m_always->GetValue(); }

private:
    ::CheckBox* m_always{nullptr};
};

wxWindow* question_parent()
{
    wxWindow* parent = wxGetApp().mainframe;
    for (wxWindowList::compatibility_iterator node = wxTopLevelWindows.GetFirst(); node; node = node->GetNext()) {
        auto* dlg = dynamic_cast<wxDialog*>(node->GetData());
        if (dlg != nullptr && dlg->IsModal() && dlg->IsShown())
            parent = dlg; // above the plugin's own modal window
    }
    return parent;
}

// Everything below runs on the UI thread. Throws std::runtime_error with the plugin's message.
struct Live
{
    GUI_App&          app;
    PresetBundle&     bundle;
    Plater&           plater;
    Tab&              tab;
    PresetCollection& collection;
};

Live live(pp::Category category)
{
    GUI_App& app = wxGetApp();
    if (app.is_closing())
        throw std::runtime_error("EdgeSlicer is closing");
    if (app.preset_bundle == nullptr || app.plater() == nullptr || app.mainframe == nullptr)
        throw std::runtime_error("EdgeSlicer's main window is not available");
    const Preset::Type type = type_of(category);
    Tab*               tab  = app.get_tab(type);
    if (tab == nullptr)
        throw std::runtime_error(std::string("the ") + pp::category_name(category) + " settings tab is not available");
    if (!tab->supports_printer_technology(app.preset_bundle->printers.get_selected_preset().printer_technology()))
        throw std::runtime_error(std::string("the ") + pp::category_name(category) + " preset is not used by the selected printer");
    PresetCollection& collection = type == Preset::TYPE_FILAMENT ? app.preset_bundle->filaments :
                                   type == Preset::TYPE_PRINTER  ? static_cast<PresetCollection&>(app.preset_bundle->printers) :
                                                                   app.preset_bundle->prints;
    return Live{app, *app.preset_bundle, *app.plater(), *tab, collection};
}

std::string invalid(const std::string& reason) { return std::string(pp::k_invalid_prefix) + reason; }

// The preset a 1-based filament slot holds, by its internal name.
std::string slot_preset(PresetBundle& bundle, int slot_number)
{
    if (slot_number < 1 || size_t(slot_number) > bundle.filament_presets.size())
        throw std::invalid_argument(invalid("filament slot " + std::to_string(slot_number) + " is out of range; this printer has " +
                                            std::to_string(bundle.filament_presets.size()) + " filament slot(s)"));
    const std::string& assigned = bundle.filament_presets[size_t(slot_number) - 1];
    const Preset*      preset   = assigned.empty() ? nullptr : bundle.filaments.find_preset(assigned, false);
    if (preset == nullptr)
        throw std::runtime_error("filament slot " + std::to_string(slot_number) + " has no filament preset");
    return preset->name;
}

// A preset the plugin names: its internal name or the name the dropdown shows (alias).
Preset* find_named(Live& l, pp::Category category, const std::string& name, int slot_number)
{
    Preset* p = l.collection.find_preset(name, false);
    if (p == nullptr) {
        const std::string by_alias = category == pp::Category::Filament && slot_number > 0 ?
                                         l.bundle.get_filament_name_by_alias_for_slot(name, size_t(slot_number - 1), hide_generic_filament_dupes()) :
                                         l.bundle.get_preset_name_by_alias(type_of(category), name);
        if (!by_alias.empty())
            p = l.collection.find_preset(by_alias, false);
    }
    return p;
}

pp::BindResult bind_on_ui(const pp::BindRequest& r)
{
    pp::BindResult out;
    Live           l = live(r.category);
    std::string    target = l.collection.get_edited_preset().name;
    std::string    assigned;
    if (r.category == pp::Category::Filament && r.slot_number > 0)
        target = assigned = slot_preset(l.bundle, r.slot_number);

    if (!r.preset_name.empty()) {
        Preset* p = find_named(l, r.category, r.preset_name, r.slot_number);
        if (p == nullptr)
            throw std::invalid_argument(invalid(std::string("no ") + pp::category_name(r.category) + " preset named \"" + r.preset_name + "\""));
        // Only what the dropdown offers (visible and compatible), or the slot's own assignment.
        if (p->name != target && p->name != assigned && (!p->is_visible || !p->is_compatible))
            throw std::invalid_argument(invalid("the " + std::string(pp::category_name(r.category)) + " preset \"" + r.preset_name +
                                                "\" is not offered for the selected printer"));
        target = p->name;
    }

    // The normal selection, with its unsaved-changes question; a cancel changes nothing here.
    if (l.collection.get_edited_preset().name != target) {
        if (!l.tab.select_preset(target))
            throw std::runtime_error("selecting \"" + target + "\" was cancelled; nothing was changed");
        if (l.collection.get_edited_preset().name != target)
            throw std::runtime_error("the edited " + std::string(pp::category_name(r.category)) + " preset is \"" +
                                     l.collection.get_edited_preset().name + "\", not \"" + target + "\"");
        // Tab::select_preset already told the plater (load_current_preset -> update()), as for a
        // pick in the dropdown.
        out.selection_changed = true;
    }

    if (r.category == pp::Category::Filament && r.slot_number > 0) {
        const size_t idx = size_t(r.slot_number - 1);
        if (l.bundle.filament_presets[idx] != target) {
            // The filament branch of Plater::priv::on_select_preset (the sidebar's slot combo).
            const bool was_support = is_support_filament(int(idx));
            l.bundle.set_filament_preset(idx, target);
            l.plater.update_project_dirty_from_presets();
            if (l.app.app_config != nullptr)
                l.bundle.export_selections(*l.app.app_config);
            Sidebar& sidebar = l.plater.sidebar();
            sidebar.update_dynamic_filament_list();
            sidebar.update_color_mix_panel();
            if (is_support_filament(int(idx)) != was_support)
                sidebar.auto_calc_flushing_volumes(int(idx));
            std::vector<PlaterPresetComboBox*>& combos = sidebar.combos_filament();
            if (idx < combos.size() && combos[idx] != nullptr)
                combos[idx]->update();
            l.plater.on_config_change(l.bundle.full_config());
            out.slot_assignment_changed = true;
        }
        // The filament tab now edits this slot (as PlaterPresetComboBox::switch_to_tab records).
        if (TabPresetComboBox* combo = l.tab.get_combo_box())
            combo->set_filament_idx(int(idx));
        out.slot_snapshot = slot_preset(l.bundle, r.slot_number);
    }
    out.ok          = true;
    out.target_name = target;
    return out;
}

void check_target(Live& l, const pp::ApplyRequest& r)
{
    const std::string edited = l.collection.get_edited_preset().name;
    if (edited != r.target_name)
        throw std::runtime_error("the edited " + std::string(pp::category_name(r.category)) + " preset is now \"" + edited +
                                 "\", not \"" + r.target_name + "\"; nothing was applied");
    if (r.category == pp::Category::Filament && r.slot_number > 0) {
        const std::string now = slot_preset(l.bundle, r.slot_number);
        if (now != r.slot_snapshot)
            throw std::runtime_error("filament slot " + std::to_string(r.slot_number) + " now holds \"" + now + "\", not \"" +
                                     r.slot_snapshot + "\"; nothing was applied");
    }
    if (r.category == pp::Category::Process && l.bundle.nozzle_tool_view() >= 0)
        throw std::runtime_error("the process tab shows one nozzle's settings; go back to the whole process, then try again");
    if (l.tab.shows_nozzle_size_view())
        throw std::runtime_error("the filament tab shows one nozzle size's values; go back to the preset's own values, then try again");
}

pp::ApplyResult apply_on_ui(const pp::ApplyRequest& r)
{
    pp::ApplyResult out;
    Live            l = live(r.category);
    check_target(l, r);
    const Preset&      edited  = l.collection.get_edited_preset();
    out.changed                = int(edited.config.diff(r.delta).size());
    // One load_config(): only the changed keys are written, each changed row shows its revert
    // arrow, ConfigManipulation's toggles run once, and Tab::update() hands the tab's config to the
    // plater (MainFrame::on_config_changed), exactly as a user edit does. No update_visibility()
    // (a pass over every page plus a page-tree rebuild and layout) and no second
    // on_config_change(full_config()): both were per commit and made writes slow (owner
    // 2026-12-03). The Bambu settings view reveals newly changed rows itself
    // (update_changed_ui -> update_view_exceptions).
    l.tab.load_config(r.delta);
    out.dirty = l.collection.get_edited_preset().is_dirty;
    if (r.category == pp::Category::Filament)
        for (size_t i = 0; i < l.bundle.filament_presets.size(); ++i) {
            const Preset* p = l.bundle.filaments.find_preset(l.bundle.filament_presets[i], false);
            if (p != nullptr && p->name == r.target_name)
                out.shared_slots.push_back(int(i) + 1);
        }
    out.ok = true;
    return out;
}

// One notification per burst: commits within k_burst of each other are summed.
class BurstNotifier : public wxEvtHandler
{
public:
    static BurstNotifier& instance()
    {
        static BurstNotifier* n = new BurstNotifier(); // lives until exit; owns its timer
        return *n;
    }

    // UI thread.
    void add(const std::string& plugin_name, const pp::ApplyRequest& r, const pp::ApplyResult& result)
    {
        Pending& p = m_pending[plugin_name];
        p.commits += 1;
        p.changed += result.changed;
        p.presets.insert(r.target_name);
        if (!m_timer.IsRunning())
            m_timer.StartOnce(k_burst_ms);
    }

private:
    static constexpr int k_burst_ms = 1500;
    struct Pending
    {
        int                   commits = 0;
        int                   changed = 0;
        std::set<std::string> presets;
    };

    BurstNotifier()
    {
        m_timer.SetOwner(this);
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) { flush(); });
    }

    void flush()
    {
        std::map<std::string, Pending> pending;
        pending.swap(m_pending);
        Plater* plater = wxGetApp().plater();
        if (plater == nullptr || plater->get_notification_manager() == nullptr)
            return;
        for (const auto& [name, p] : pending) {
            std::string presets;
            for (const std::string& n : p.presets)
                presets += (presets.empty() ? "\"" : ", \"") + n + "\"";
            const std::string text = p.changed == 0 ?
                                         format(_u8L("Plugin \"%1%\" set preset values that were already in place (%2%)."), name, presets) :
                                         format(_u8L("Plugin \"%1%\" changed %2% setting(s) in %3%. The preset shows as modified: save it to keep "
                                                     "the changes."),
                                                name, p.changed, presets);
            plater->get_notification_manager()->push_notification(NotificationType::CustomNotification,
                                                                  NotificationManager::NotificationLevel::RegularNotificationLevel, text);
        }
    }

    wxTimer                        m_timer;
    std::map<std::string, Pending> m_pending;
};

class GuiPresetUi : public pp::PresetUi
{
public:
    bool window_shown() override
    {
        if (wxTheApp == nullptr)
            return false;
        try {
            return plugin_host::run_on_ui_blocking([]() {
                MainFrame* frame = wxGetApp().mainframe;
                return frame != nullptr && frame->IsShown() && !wxGetApp().is_closing() && wxGetApp().plater() != nullptr;
            });
        } catch (...) {
            return false;
        }
    }

    pp::WriteAnswer ask(const pp::WriteQuestion& question) override
    {
        if (wxTheApp == nullptr)
            return {};
        try {
            return plugin_host::run_on_ui_blocking([question]() {
                PluginPresetDialog dlg(question_parent(), question);
                pp::WriteAnswer    a;
                a.allow  = dlg.ShowModal() == wxID_YES;
                a.always = a.allow && dlg.always();
                return a;
            });
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(warning) << "plugin preset question not shown: " << ex.what();
            return {};
        }
    }

    pp::BindResult bind(const pp::BindRequest& request) override
    {
        pp::BindResult failed;
        try {
            return plugin_host::run_on_ui_blocking([request]() { return bind_on_ui(request); });
        } catch (const std::exception& ex) {
            failed.error = ex.what();
        }
        return failed;
    }

    bool edited_config(const pp::ApplyRequest& target, DynamicPrintConfig& out, std::string& error) override
    {
        try {
            out = plugin_host::run_on_ui_blocking([target]() {
                Live l = live(target.category);
                check_target(l, target);
                return DynamicPrintConfig(l.collection.get_edited_preset().config);
            });
            return true;
        } catch (const std::exception& ex) {
            error = ex.what();
            return false;
        }
    }

    pp::ApplyResult validate_and_apply(pp::ApplyRequest& request, const Validator& validate) override
    {
        pp::ApplyResult failed;
        try {
            // One trip to the UI thread for the whole commit: target check, validation against the
            // edited preset in place (no copy), apply.
            pp::ApplyRequest work = request;
            auto             done = plugin_host::run_on_ui_blocking([work, validate]() mutable {
                Live l = live(work.category);
                check_target(l, work);
                pp::ApplyResult out;
                if (!validate(l.collection.get_edited_preset().config, work, out.error)) {
                    out.invalid = true;
                    return std::make_pair(out, work);
                }
                return std::make_pair(apply_on_ui(work), work);
            });
            request = std::move(done.second);
            return done.first;
        } catch (const std::exception& ex) {
            failed.error = ex.what();
        }
        return failed;
    }

    pp::ApplyResult apply(const pp::ApplyRequest& request) override
    {
        pp::ApplyResult failed;
        try {
            return plugin_host::run_on_ui_blocking([request]() { return apply_on_ui(request); });
        } catch (const std::exception& ex) {
            failed.error = ex.what();
        }
        return failed;
    }

    void notify(const std::string& plugin_name, const pp::ApplyRequest& request, const pp::ApplyResult& result) override
    {
        if (wxTheApp == nullptr)
            return;
        pp::ApplyRequest summary;
        summary.category    = request.category;
        summary.target_name = request.target_name;
        wxGetApp().CallAfter([plugin_name, summary, result]() { BurstNotifier::instance().add(plugin_name, summary, result); });
    }
};

} // namespace

} // namespace GUI

namespace plugin_preset {
PresetUi& gui_preset_ui()
{
    static GUI::GuiPresetUi ui;
    return ui;
}
} // namespace plugin_preset

} // namespace Slic3r
