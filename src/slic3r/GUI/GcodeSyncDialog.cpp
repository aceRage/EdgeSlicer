#include "GcodeSyncDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "format.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "NotificationManager.hpp"
#include "Plater.hpp"
#include "Tab.hpp"
#include "GcodeCompareDialog.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"

#include "Widgets/Button.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/Label.hpp"

#include <boost/log/trivial.hpp>

#include <wx/choicdlg.h>
#include <wx/choice.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/stattext.h>

#include <algorithm>
#include <cmath>

namespace Slic3r {
namespace GUI {

using GcodeSync::FieldStatus;
using GcodeSync::State;

namespace GcodeSyncUi {

namespace {

// App config section: "<printer>|<key>" -> "keep:<hash>" (Keep mine), "seen:<hash>" (notified) or
// "auto:<hash>" (applied automatically and notified; read by PresetBundle::load_presets for keep),
// where <hash> is GcodeSync::text_hash of the system text the field was compared with.
const char *SECTION = "gcode_sync";

std::string config_key(const std::string &printer, const std::string &key) { return printer + "|" + key; }

std::string stored(const std::string &printer, const std::string &key)
{
    return wxGetApp().app_config ? wxGetApp().app_config->get(SECTION, config_key(printer, key)) : std::string();
}

bool was_seen(const std::string &printer, const std::string &key, const std::string &parent_text)
{
    const std::string h = GcodeSync::text_hash(parent_text);
    const std::string v = stored(printer, key);
    return v == "seen:" + h || v == "keep:" + h;
}

void mark_seen(const std::string &printer, const std::string &key, const std::string &parent_text)
{
    if (wxGetApp().app_config == nullptr || was_seen(printer, key, parent_text))
        return;
    wxGetApp().app_config->set(SECTION, config_key(printer, key), "seen:" + GcodeSync::text_hash(parent_text));
}

wxString join_names(const std::vector<std::string> &names)
{
    wxString out;
    for (size_t i = 0; i < names.size(); ++i) {
        if (i)
            out += ", ";
        out += from_u8(names[i]);
    }
    return out;
}

} // namespace

const GcodeSync::History &history()
{
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    return bundle && bundle->gcode_history ? *bundle->gcode_history : GcodeSync::History::app();
}

wxString field_label(const std::string &key)
{
    if (key == "file_start_gcode") return _L("File header G-code");
    if (key == "machine_start_gcode") return _L("Machine start G-code");
    if (key == "machine_end_gcode") return _L("Machine end G-code");
    if (key == "printing_by_object_gcode") return _L("Printing by object G-code");
    if (key == "before_layer_change_gcode") return _L("Before layer change G-code");
    if (key == "layer_change_gcode") return _L("Layer change G-code");
    if (key == "time_lapse_gcode") return _L("Timelapse G-code");
    if (key == "change_filament_gcode") return _L("Change filament G-code");
    if (key == "change_extrusion_role_gcode") return _L("Change extrusion role G-code");
    if (key == "machine_pause_gcode") return _L("Pause G-code");
    if (key == "template_custom_gcode") return _L("Template Custom G-code");
    if (key == "filament_start_gcode") return _L("Filament start G-code");
    if (key == "filament_end_gcode") return _L("Filament end G-code");
    if (key == "filament_change_extrusion_role_gcode") return _L("Change extrusion role G-code (filament)");
    return from_u8(key);
}

wxString state_text(const FieldStatus &st, bool kept)
{
    // Short, "Word: detail." - the line sits next to its buttons under the field.
    switch (st.state) {
    case State::Follows: return _L("No changes: up to date.");
    case State::Stale: return _L("Old system text: follows the current one.");
    case State::UpToDate:
        return format_wxstr(_L_PLURAL("Edited: %1% change from system defaults.", "Edited: %1% changes from system defaults.", st.system_lines),
                            st.system_lines);
    case State::Custom: return _L("Custom: not based on the system G-code.");
    case State::UpdateAvailable:
        if (kept)
            return _L("Kept yours: update not applied.");
        return st.clean ? _L("Update available: merges cleanly.") : _L("Update available: needs your choice.");
    }
    return wxString();
}

wxString state_detail(const FieldStatus &st)
{
    if (st.state == State::UpdateAvailable)
        return format_wxstr(_L("EdgeSlicer changed %1% lines of the system G-code since your copy's base; you changed %2%."), st.edge_lines,
                            st.user_lines);
    if (st.state == State::Custom)
        return format_wxstr(_L("%1%%% alike to the system G-code. Compare only; it is never merged."), int(std::lround(st.similarity * 100.)));
    return wxString();
}

bool is_kept(const std::string &printer, const FieldStatus &st)
{
    return stored(printer, st.key) == "keep:" + GcodeSync::text_hash(st.parent_text);
}

void set_kept(const std::string &printer, const FieldStatus &st)
{
    if (wxGetApp().app_config)
        wxGetApp().app_config->set(SECTION, config_key(printer, st.key), "keep:" + GcodeSync::text_hash(st.parent_text));
}

static PresetCollection *collection(Preset::Type type)
{
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return nullptr;
    if (type == Preset::TYPE_PRINTER)
        return &bundle->printers;
    if (type == Preset::TYPE_FILAMENT)
        return &bundle->filaments;
    return nullptr;
}

std::vector<FieldStatus> preset_fields(Preset::Type type, const std::string &name)
{
    PresetCollection *presets = collection(type);
    if (presets == nullptr)
        return {};
    const Preset *preset = presets->find_preset(name, false);
    if (preset == nullptr || !preset->is_user())
        return {};
    const Preset *parent = presets->get_preset_parent(*preset);
    if (parent == nullptr || !parent->is_system)
        return {};
    const Preset &edited = presets->get_edited_preset();
    return GcodeSync::check_config(edited.name == name ? edited.config : preset->config, *parent, history(), &preset->gcode_bases);
}

std::vector<std::pair<std::string, std::vector<FieldStatus>>> scan_all(Preset::Type type)
{
    std::vector<std::pair<std::string, std::vector<FieldStatus>>> out;
    PresetCollection *presets = collection(type);
    if (presets == nullptr)
        return out;
    std::vector<std::string> names;
    for (const Preset &preset : *presets)
        if (preset.is_user())
            names.push_back(preset.name);
    for (const std::string &name : names) {
        std::vector<FieldStatus> fields = preset_fields(type, name);
        if (!fields.empty())
            out.emplace_back(name, std::move(fields));
    }
    return out;
}

void notify_at_startup()
{
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr || wxGetApp().plater() == nullptr)
        return;

    using Item = std::pair<Preset::Type, std::string>; // a printer or (PR 3) a filament
    std::vector<Item> updated;                         // presets with a field update not notified before
    size_t            custom = 0;
    for (Preset::Type type : {Preset::TYPE_PRINTER, Preset::TYPE_FILAMENT})
        for (const auto &[name, fields] : scan_all(type)) {
            bool any = false;
            for (const FieldStatus &st : fields) {
                if (st.state == State::Custom)
                    ++custom;
                if (st.state == State::UpdateAvailable && !was_seen(name, st.key, st.parent_text)) {
                    mark_seen(name, st.key, st.parent_text);
                    any = true;
                }
            }
            if (any)
                updated.emplace_back(type, name);
        }
    std::vector<Item> auto_applied;
    for (const GcodeSync::LoadEvent &ev : bundle->gcode_sync_events) {
        if (ev.kind != GcodeSync::LoadEvent::Kind::AutoMerged)
            continue;
        const Preset::Type type    = ev.filament ? Preset::TYPE_FILAMENT : Preset::TYPE_PRINTER;
        PresetCollection  &presets = *collection(type);
        const Preset      *preset  = presets.find_preset(ev.printer, false);
        const Preset      *parent  = preset ? presets.get_preset_parent(*preset) : nullptr;
        std::string        parent_text;
        if (parent == nullptr || !GcodeSync::get_gcode(parent->config, ev.key, parent_text))
            continue;
        // Its own marker: an earlier "update available" notice for the same text must not hide
        // that the update has now been applied.
        const std::string mark = "auto:" + GcodeSync::text_hash(parent_text);
        if (wxGetApp().app_config == nullptr || stored(ev.printer, ev.key) == mark)
            continue;
        wxGetApp().app_config->set(SECTION, config_key(ev.printer, ev.key), mark);
        const Item item(type, ev.printer);
        if (std::find(auto_applied.begin(), auto_applied.end(), item) == auto_applied.end())
            auto_applied.push_back(item);
    }
    auto names_of = [](const std::vector<Item> &items, Preset::Type type) {
        std::vector<std::string> out;
        for (const Item &item : items)
            if (item.first == type)
                out.push_back(item.second);
        return out;
    };
    const std::vector<std::string> updated_printers  = names_of(updated, Preset::TYPE_PRINTER);
    const std::vector<std::string> updated_filaments = names_of(updated, Preset::TYPE_FILAMENT);
    BOOST_LOG_TRIVIAL(info) << "G-code sync at startup: " << updated_printers.size() << " printers and " << updated_filaments.size()
                            << " filaments with new updates, " << auto_applied.size() << " updated automatically, " << custom
                            << " custom fields, " << bundle->gcode_sync_events.size() << " load events";
    if (updated.empty() && auto_applied.empty())
        return;

    std::string text;
    if (!updated_printers.empty())
        text = into_u8(format_wxstr(_L_PLURAL("EdgeSlicer has updated the system G-code of %1% printer whose G-code you edited: %2%.",
                                              "EdgeSlicer has updated the system G-code of %1% printers whose G-code you edited: %2%.",
                                              updated_printers.size()),
                                    updated_printers.size(), join_names(updated_printers)));
    if (!updated_filaments.empty()) {
        if (!text.empty())
            text += " ";
        text += into_u8(format_wxstr(_L_PLURAL("EdgeSlicer has updated the system G-code of %1% filament whose G-code you edited: %2%.",
                                               "EdgeSlicer has updated the system G-code of %1% filaments whose G-code you edited: %2%.",
                                               updated_filaments.size()),
                                     updated_filaments.size(), join_names(updated_filaments)));
    }
    if (!auto_applied.empty()) {
        if (!text.empty())
            text += " ";
        std::vector<std::string> names;
        for (const Item &item : auto_applied)
            names.push_back(item.second);
        text += into_u8(format_wxstr(_L("Updates that merge cleanly were applied automatically (Preferences) to %1%; "
                                        "save the preset to keep them in its file."),
                                     join_names(names)));
    }
    if (wxGetApp().app_config)
        wxGetApp().app_config->set_dirty();
    std::vector<Item> to_review = updated;
    wxGetApp().plater()->get_notification_manager()->push_notification(
        NotificationType::CustomNotification, NotificationManager::NotificationLevel::ImportantNotificationLevel, text,
        updated.empty() ? std::string() : _u8L("Review"), [to_review](wxEvtHandler *) {
            // Not from inside the notification's own render/click pass.
            wxGetApp().CallAfter([to_review] {
                Item item = to_review.front();
                if (to_review.size() > 1) {
                    wxArrayString names;
                    for (const Item &i : to_review)
                        names.Add(i.first == Preset::TYPE_FILAMENT ? format_wxstr(_L("%1% (filament)"), from_u8(i.second))
                                                                   : from_u8(i.second));
                    wxSingleChoiceDialog pick(wxGetApp().mainframe, _L("Which preset's G-code do you want to review?"),
                                              _L("G-code updates"), names);
                    if (pick.ShowModal() != wxID_OK)
                        return;
                    item = to_review[size_t(pick.GetSelection())];
                }
                review(wxGetApp().mainframe, item.second, item.first);
            });
            return true;
        });
}

void notify_loaded_project()
{
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr || wxGetApp().plater() == nullptr)
        return;
    std::vector<FieldStatus> fields  = GcodeSync::check_loaded_project(bundle->printers, history());
    const std::string        printer = bundle->printers.get_selected_preset().name;
    fields.erase(std::remove_if(fields.begin(), fields.end(), [&printer](const FieldStatus &st) { return is_kept(printer, st); }),
                 fields.end());
    BOOST_LOG_TRIVIAL(info) << "G-code sync: project loaded on " << printer << ", " << fields.size()
                            << " machine G-code fields behind the system printer";
    if (fields.empty())
        return;

    wxString list;
    for (const FieldStatus &st : fields) {
        if (!list.empty())
            list += ", ";
        list += field_label(st.key) + " (" +
                (st.state == State::Stale ? _L("an earlier system text") : _L("edited, the system text changed since")) + ")";
    }
    const std::string text = into_u8(
        format_wxstr(_L("This project's printer G-code is older than the G-code EdgeSlicer ships for %1%: %2%. The project keeps "
                        "its own G-code; compare it, or use Printer settings > Machine G-code to update it."),
                     from_u8(printer), list));
    wxGetApp().plater()->get_notification_manager()->push_notification(
        NotificationType::CustomNotification, NotificationManager::NotificationLevel::WarningNotificationLevel, text, _u8L("Compare"),
        [fields, printer](wxEvtHandler *) {
            // Not from inside the notification's own render/click pass. The texts are the ones the project had.
            wxGetApp().CallAfter([fields, printer] {
                size_t pick = 0;
                if (fields.size() > 1) {
                    wxArrayString names;
                    for (const FieldStatus &st : fields)
                        names.Add(field_label(st.key));
                    wxSingleChoiceDialog dlg(wxGetApp().mainframe, _L("Which G-code do you want to compare?"), _L("Project G-code"),
                                             names);
                    if (dlg.ShowModal() != wxID_OK)
                        return;
                    pick = size_t(dlg.GetSelection());
                }
                const FieldStatus &st    = fields[pick];
                const wxString     title = field_label(st.key) + " - " + from_u8(printer);
                if (st.state == State::UpdateAvailable)
                    GcodeCompareDialog::show_three_way(wxGetApp().mainframe, title, st.base, st.user_text, st.parent_text);
                else
                    GcodeCompareDialog::show_two_way(wxGetApp().mainframe, title, st.user_text, st.parent_text, _L("Project"),
                                                     _L("System G-code"));
            });
            return true;
        });
}

void compare_with_system(wxWindow *parent, const std::string &printer, const FieldStatus &st)
{
    GcodeCompareDialog::show_two_way(parent, field_label(st.key) + " - " + from_u8(printer), st.user_text, st.parent_text, _L("Yours"),
                                     _L("System G-code"));
}

void review(wxWindow *parent, const std::string &printer, Preset::Type type)
{
    if (type == Preset::TYPE_PRINTER) {
        // PR 3: a printer with no system parent has nothing to review until it is linked.
        PresetBundle *bundle = wxGetApp().preset_bundle;
        const Preset *preset = bundle ? bundle->printers.find_preset(printer, false) : nullptr;
        if (preset != nullptr && GcodeSync::is_detached(bundle->printers, *preset)) {
            offer_link(parent, printer);
            return;
        }
    }
    std::vector<FieldStatus> fields = preset_fields(type, printer);
    if (fields.empty()) {
        MessageDialog(parent,
                      format_wxstr(type == Preset::TYPE_FILAMENT ? _L("Every filament G-code field of %1% follows the system G-code.")
                                                                 : _L("Every machine G-code field of %1% follows the system G-code."),
                                   from_u8(printer)),
                      _L("G-code updates"), wxOK | wxICON_INFORMATION)
            .ShowModal();
        return;
    }
    GcodeSyncDialog dlg(parent, printer, fields, type);
    if (dlg.ShowModal() != wxID_OK)
        return;
    const std::vector<GcodeSyncDialog::Choice> choices = dlg.choices();

    std::vector<std::pair<const FieldStatus *, std::string>> edits;
    for (size_t i = 0; i < fields.size() && i < choices.size(); ++i) {
        const FieldStatus &st = fields[i];
        switch (choices[i]) {
        case GcodeSyncDialog::Choice::KeepMine: set_kept(printer, st); break;
        case GcodeSyncDialog::Choice::Apply:
            // A merge with conflicts holds conflict markers: never applied.
            if (st.state == State::UpdateAvailable && st.clean)
                edits.emplace_back(&st, st.merged);
            break;
        case GcodeSyncDialog::Choice::UseSystem: edits.emplace_back(&st, st.parent_text); break;
        case GcodeSyncDialog::Choice::Leave: break;
        }
    }
    if (wxGetApp().app_config)
        wxGetApp().app_config->set_dirty();
    if (edits.empty())
        return;

    // The new text goes into the preset as an unsaved edit, so the preset has to be the selected one.
    PresetCollection *presets = collection(type);
    Tab              *tab     = wxGetApp().get_tab(type);
    if (presets == nullptr || tab == nullptr)
        return;
    if (presets->get_edited_preset().name != printer) {
        tab->select_preset(printer);
        if (presets->get_edited_preset().name != printer)
            return; // the switch was cancelled (unsaved changes of the preset selected before)
    }
    size_t applied = 0;
    for (const auto &[st, value] : edits) {
        const DynamicPrintConfig &cfg = presets->get_edited_preset().config;
        std::string               now;
        if (!GcodeSync::get_gcode(cfg, st->key, now) || now != st->user_text) {
            BOOST_LOG_TRIVIAL(warning) << "G-code sync: " << printer << ": " << st->key << " changed since the review opened; left alone";
            continue;
        }
        tab->set_custom_gcode(st->key, value);
        Tab::validate_custom_gcode(field_label(st->key), value);
        BOOST_LOG_TRIVIAL(warning) << "G-code sync: " << printer << ": " << st->key << " replaced by "
                                   << (value == st->parent_text ? "the system G-code" : "the merged update") << " (unsaved)";
        ++applied;
    }
    if (applied == 0)
        return;
    tab->update_dirty();
    tab->update();
    if (wxGetApp().plater())
        wxGetApp().plater()->get_notification_manager()->push_notification(
            into_u8(format_wxstr(type == Preset::TYPE_FILAMENT
                                     ? _L("The new G-code is in %1% as an unsaved change. Save the filament to keep it, or discard the change.")
                                     : _L("The new G-code is in %1% as an unsaved change. Save the printer to keep it, or discard the change."),
                                 from_u8(printer))));
}

wxString link_text(const std::vector<GcodeSync::AttachCandidate> &candidates)
{
    if (candidates.empty())
        return wxString();
    const GcodeSync::AttachCandidate &best = candidates.front();
    const size_t                      tied = GcodeSync::tied_count(candidates);
    const int                         pct  = int(std::lround(best.score * 100.));
    if (tied > 1)
        return format_wxstr(_L("Not linked to a system printer, so it gets no G-code updates. Closest: %1% and %2% more (%3%%% alike)."),
                            from_u8(best.preset->name), tied - 1, pct);
    return format_wxstr(_L("Not linked to a system printer, so it gets no G-code updates. Closest: %1% (%2%%% alike)."),
                        from_u8(best.preset->name), pct);
}

void offer_link(wxWindow *parent, const std::string &printer)
{
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return;
    PresetCollection &printers = bundle->printers;
    const Preset     *preset   = printers.find_preset(printer, false);
    if (preset == nullptr || !GcodeSync::is_detached(printers, *preset))
        return;
    const Preset &edited = printers.get_edited_preset();
    const std::vector<GcodeSync::AttachCandidate> candidates =
        GcodeSync::attach_candidates(printers, edited.name == printer ? edited.config : preset->config, history());
    if (candidates.empty()) {
        MessageDialog(parent,
                      format_wxstr(_L("The G-code of %1% is not close enough to any system printer of its model or vendor to link it."),
                                   from_u8(printer)),
                      _L("Link to system printer"), wxOK | wxICON_INFORMATION)
            .ShowModal();
        return;
    }
    // Several equally good matches (nozzle variants with the same G-code): the user picks; nothing picks for them.
    size_t       pick = 0;
    const size_t tied = GcodeSync::tied_count(candidates);
    if (tied > 1) {
        wxArrayString names;
        for (size_t i = 0; i < tied; ++i)
            names.Add(from_u8(candidates[i].preset->name));
        wxSingleChoiceDialog dlg(parent,
                                 format_wxstr(_L("These system printers match %1% equally well. Which one is it a copy of?"), from_u8(printer)),
                                 _L("Link to system printer"), names);
        if (dlg.ShowModal() != wxID_OK)
            return;
        pick = size_t(dlg.GetSelection());
    }
    const GcodeSync::AttachCandidate &c = candidates[pick];
    wxString msg = format_wxstr(_L("Link %1% to the system printer %2%?"), from_u8(printer), from_u8(c.preset->name)) + "\n\n" +
                   _L("It then receives EdgeSlicer's G-code updates for that printer, like a printer copied with Save as. "
                      "Settings equal to the system printer follow it; your other settings, edited G-code included, are kept.");
    if (c.stale_fields > 0)
        msg += "\n\n" + format_wxstr(_L_PLURAL("%1% G-code field holds an earlier, unedited text of %2%; it takes the current one.",
                                                "%1% G-code fields hold an earlier, unedited text of %2%; they take the current one.",
                                                c.stale_fields),
                                      c.stale_fields, from_u8(c.preset->name));
    msg += "\n\n" + _L("Nothing is saved until you save the printer.");
    if (MessageDialog(parent, msg, _L("Link to system printer"), wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION).ShowModal() != wxID_YES)
        return;

    Tab *tab = wxGetApp().get_tab(Preset::TYPE_PRINTER);
    if (tab == nullptr)
        return;
    if (printers.get_edited_preset().name != printer) {
        tab->select_preset(printer);
        if (printers.get_edited_preset().name != printer)
            return; // the switch was cancelled
    }
    const Preset *system_printer = printers.find_preset(c.preset->name, false);
    if (system_printer == nullptr || !system_printer->is_system)
        return;
    DynamicPrintConfig             config   = printers.get_edited_preset().config;
    const std::vector<std::string> followed = GcodeSync::link_to_system(config, *system_printer, history());
    BOOST_LOG_TRIVIAL(warning) << "G-code sync: " << printer << " linked to " << system_printer->name << " (unsaved), " << followed.size()
                               << " earlier system texts take the current one";
    tab->load_config(config);
    tab->update_dirty();
    tab->update();
    if (wxGetApp().plater())
        wxGetApp().plater()->get_notification_manager()->push_notification(into_u8(
            format_wxstr(_L("%1% is linked to %2% as an unsaved change. Save the printer to keep the link, or discard the change."),
                         from_u8(printer), from_u8(system_printer->name))));
}

} // namespace GcodeSyncUi

GcodeSyncDialog::GcodeSyncDialog(wxWindow *parent, const std::string &printer, const std::vector<FieldStatus> &fields, Preset::Type type)
    : DPIDialog(parent ? parent : static_cast<wxWindow *>(wxGetApp().mainframe), wxID_ANY, _L("G-code updates"), wxDefaultPosition,
                wxDefaultSize, wxCAPTION | wxCLOSE_BOX | wxRESIZE_BORDER)
    , m_printer(printer)
    , m_fields(fields)
{
    SetBackgroundColour(*wxWHITE);
    SetFont(Label::Body_14);
    const int gap = FromDIP(8);

    auto *v_sizer = new wxBoxSizer(wxVERTICAL);
    auto *intro   = new wxStaticText(this, wxID_ANY,
                                     format_wxstr(type == Preset::TYPE_FILAMENT ?
                                                      _L("The filament G-code of %1% differs from its system filament's. For each field, choose what to do. "
                                                         "Nothing is saved: the result is an unsaved change of the filament that you save or discard as usual.") :
                                                      _L("The machine G-code of %1% differs from its system printer's. For each field, choose what to do. "
                                                         "Nothing is saved: the result is an unsaved change of the printer that you save or discard as usual."),
                                                  from_u8(printer)));
    intro->Wrap(FromDIP(600));
    v_sizer->Add(intro, 0, wxALL, gap);

    auto *scroll = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL);
    scroll->SetBackgroundColour(*wxWHITE);
    scroll->SetScrollRate(0, FromDIP(10));
    auto *rows = new wxBoxSizer(wxVERTICAL);

    for (size_t i = 0; i < m_fields.size(); ++i) {
        const FieldStatus &st   = m_fields[i];
        const bool         kept = GcodeSyncUi::is_kept(printer, st);

        auto *title = new wxStaticText(scroll, wxID_ANY, GcodeSyncUi::field_label(st.key));
        title->SetFont(Label::Head_14);
        rows->Add(title, 0, wxLEFT | wxRIGHT | wxTOP, gap);
        wxString state_label = GcodeSyncUi::state_text(st, kept);
        if (const wxString detail = GcodeSyncUi::state_detail(st); !detail.empty())
            state_label += " " + detail;
        auto *state = new wxStaticText(scroll, wxID_ANY, state_label);
        state->Wrap(FromDIP(580));
        rows->Add(state, 0, wxLEFT | wxRIGHT | wxTOP, gap / 2);

        std::vector<Choice> options;
        wxArrayString       labels;
        auto add = [&](Choice c, const wxString &label) {
            options.push_back(c);
            labels.Add(label);
        };
        int selection = 0;
        switch (st.state) {
        case State::UpdateAvailable:
            if (st.clean)
                add(Choice::Apply, _L("Apply update"));
            add(Choice::Leave, _L("Decide later"));
            add(Choice::KeepMine, _L("Keep mine"));
            add(Choice::UseSystem, _L("Use system G-code"));
            // A clean update is preselected unless the user kept theirs; a conflict never is.
            selection = st.clean && !kept ? 0 : (st.clean ? 1 : 0);
            break;
        case State::Stale:
            add(Choice::UseSystem, _L("Use system G-code"));
            add(Choice::Leave, _L("Decide later"));
            break;
        default:
            add(Choice::Leave, _L("No change"));
            add(Choice::UseSystem, _L("Use system G-code"));
            break;
        }

        auto *line   = new wxBoxSizer(wxHORIZONTAL);
        auto *choice = new wxChoice(scroll, wxID_ANY, wxDefaultPosition, wxDefaultSize, labels);
        choice->SetSelection(selection);
        line->Add(choice, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);

        auto *compare = new Button(scroll, _L("Compare") + dots);
        compare->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
        const bool three_way = st.state == State::UpdateAvailable;
        compare->SetToolTip(three_way ? _L("Your G-code, the result of the update (conflicts marked) and the system G-code side by side")
                                      : _L("Your G-code side by side with the system G-code"));
        compare->Bind(wxEVT_BUTTON, [this, i, three_way](wxCommandEvent &) {
            const FieldStatus &f = m_fields[i];
            if (three_way)
                GcodeCompareDialog::show_three_way(this, GcodeSyncUi::field_label(f.key) + " - " + from_u8(m_printer), f.base, f.user_text,
                                                   f.parent_text);
            else
                GcodeSyncUi::compare_with_system(this, m_printer, f);
        });
        line->Add(compare, 0, wxALIGN_CENTER_VERTICAL);
        rows->Add(line, 0, wxLEFT | wxRIGHT | wxTOP, gap / 2);

        m_options.emplace_back(std::move(options));
        m_choices.push_back(choice);
    }
    rows->AddSpacer(gap);
    scroll->SetSizer(rows);
    scroll->FitInside();
    scroll->SetMinSize(wxSize(FromDIP(620), std::min(rows->GetMinSize().GetHeight(), FromDIP(460))));
    v_sizer->Add(scroll, 1, wxEXPAND);

    auto *dlg_btns = new DialogButtons(this, {"OK", "Cancel"});
    dlg_btns->GetOK()->SetLabel(_L("Apply"));
    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { EndModal(wxID_OK); });
    dlg_btns->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { EndModal(wxID_CANCEL); });
    v_sizer->Add(dlg_btns, 0, wxEXPAND | wxTOP, gap);

    SetSizerAndFit(v_sizer);
    CenterOnParent();
    wxGetApp().UpdateDlgDarkUI(this);
}

std::vector<GcodeSyncDialog::Choice> GcodeSyncDialog::choices() const
{
    std::vector<Choice> out;
    for (size_t i = 0; i < m_choices.size(); ++i) {
        const int sel = m_choices[i]->GetSelection();
        out.push_back(sel >= 0 && size_t(sel) < m_options[i].size() ? m_options[i][size_t(sel)] : Choice::Leave);
    }
    return out;
}

void GcodeSyncDialog::on_dpi_changed(const wxRect &)
{
    Fit();
    Refresh();
}

} // namespace GUI
} // namespace Slic3r
