#include "DualNozzleState.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "PartPlate.hpp"
#include "DeviceManager.hpp"
#include "DualNozzleSliceDialog.hpp"
#include "GLToolbar.hpp"
#include "Event.hpp"
#include "I18N.hpp"
#include "libslic3r/LocalesUtils.hpp"
#include "MainFrame.hpp"
#include "NotificationManager.hpp"
#include "NozzleInfo.hpp"
#include "Plater.hpp"
#include "RemoteAccess.hpp"
#include "libslic3r/BambuExtruderMap.hpp"
#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/FilamentMapDecision.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/ToolSlots.hpp"

#include <boost/format.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>

namespace Slic3r { namespace GUI { namespace DualNozzle {

using namespace DualNozzleSync;

bool preset_is_dual_nozzle_bambu()
{
    PresetBundle *pb = wxGetApp().preset_bundle;
    if (!pb || !pb->is_bbl_vendor())
        return false;
    const auto *diameters = pb->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    if (!diameters || diameters->values.size() != 2)
        return false;
    // Both keys support_different_extruders reads are printer options; it does not modify the config.
    int extruder_count = 0;
    return const_cast<DynamicPrintConfig &>(pb->printers.get_edited_preset().config).support_different_extruders(extruder_count) &&
           extruder_count == 2;
}

std::vector<int> preset_physical_extruder_map()
{
    if (PresetBundle *pb = wxGetApp().preset_bundle)
        if (const auto *pem = pb->printers.get_edited_preset().config.option<ConfigOptionInts>("physical_extruder_map"))
            return pem->values;
    return {};
}

std::vector<double> preset_nozzle_diameters()
{
    // Per-nozzle process P7: the sizes this project gives the nozzles (the printer preset's when not overridden).
    if (PresetBundle *pb = wxGetApp().preset_bundle)
        return pb->effective_nozzle_diameters();
    return {};
}

bool left_out_of_arrangement(const MachineObject *obj)
{
    if (!obj->is_pretend())
        return false;
    wxString on;
    return !wxGetEnv("SNORCA_PRETEND_ARRANGE", &on) || on != "1";
}

MachineObject *selected_machine()
{
    DeviceManager *dev = wxGetApp().getDeviceManager();
    MachineObject *obj = dev ? dev->get_selected_machine() : nullptr;
    return (obj && obj->is_multi_extruders() && !left_out_of_arrangement(obj)) ? obj : nullptr;
}

bool machine_matches_preset(MachineObject *obj)
{
    PresetBundle *pb = wxGetApp().preset_bundle;
    if (!obj || !pb)
        return false;
    return pb->printers.get_edited_preset().get_printer_type(pb) == obj->printer_type;
}

static std::string diameter_string(float d)
{
    // A decimal point in any UI language: the result is the printer's nozzle diameter that NozzleOverride and the
    // nozzle mapping parse back (upstream Orca #17079); snprintf gave "0,40" under German.
    std::string s = float_to_string_decimal_point(double(d), 2);
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

// The nozzles obj reports: mounted ones (pos 0/1) and rack slots (0x10 + n).
// `known_sizes`: without the nozzles whose size the printer did not name.
void add_reported_nozzles(DualNozzleSync::PrinterState &s, const MachineObject *obj, bool known_sizes)
{
    for (const Nozzle &n : obj->m_nozzle_data.nozzles) {
        if (known_sizes && !n.diameter_reported)
            continue;
        DualNozzleSync::PrinterNozzle pn;
        pn.pos      = n.on_rack() ? (0x10 + (n.id & 0xF)) : (n.id & 0xF);
        // H3C: a rack nozzle names its rack position (addr_id, Bambu Studio DevNozzle::GetNozzlePosId), and one whose
        // "exist" bit is clear is an empty position (DevNozzle::IsEmpty). Racks without addr_id (H2C) read as before.
        if (n.on_rack() && n.addr_id >= 0 && n.addr_id < 0x10) {
            if (!n.exist)
                continue;
            pn.pos  = 0x10 + n.addr_id;
            pn.addr = n.addr_id;
        }
        pn.diameter = diameter_string(n.diameter);
        pn.volume   = n.volume_exact;
        pn.normal   = n.is_normal();
        pn.wear     = n.wear;
        pn.fila_id  = n.fila_id;
        pn.color    = n.color_m;
        pn.size_reported = n.diameter_reported;
        s.nozzles.push_back(pn);
    }
}

DualNozzleSync::PrinterState printer_state(MachineObject *obj)
{
    DualNozzleSync::PrinterState s;
    s.physical_extruder_map = preset_physical_extruder_map();
    if (!obj)
        return s;
    s.dev_id       = obj->dev_id;
    s.dev_name     = obj->dev_name;
    s.printer_type = obj->printer_type;
    s.has_report   = obj->is_online() && obj->is_multi_extruders();
    if (!s.has_report)
        return s;

    for (const auto &kv : obj->amsList) {
        const Ams *a = kv.second;
        if (!a)
            continue;
        int ams_id = -1;
        try { ams_id = std::stoi(kv.first); } catch (...) { continue; }
        if (BambuExtruderMap::is_external_spool_ams_id(ams_id))
            continue;
        DualNozzleSync::AmsUnit unit;
        unit.ams_id            = ams_id;
        unit.physical_extruder = a->nozzle;
        // BambuStudio check_ams_status_impl: an N3S (AMS HT) unit counts as a one-slot unit.
        unit.slot_count = (a->type == 4 || BambuExtruderMap::is_ams_ht_id(ams_id)) ? 1 : 4;
        for (const auto &tv : a->trayList) {
            AmsTray *t = tv.second;
            if (!t || !t->is_exists || !t->is_tray_info_ready())
                continue;
            DualNozzleSync::Tray tray;
            tray.ams_id = ams_id;
            try { tray.slot_id = std::stoi(tv.first); } catch (...) { continue; }
            tray.color       = t->color;
            tray.type        = t->get_filament_type();
            tray.filament_id = t->setting_id;
            unit.trays.push_back(tray);
        }
        s.ams.push_back(unit);
    }

    // Each extruder's external spool holder (vir_slot 255 = right/main, 254 = left/deputy): a
    // source for that extruder's filaments when it holds an identified spool.
    for (AmsTray ext : obj->external_spools()) {
        int ams_id = -1;
        try { ams_id = std::stoi(ext.id); } catch (...) { continue; }
        if (!BambuExtruderMap::is_external_spool_ams_id(ams_id))
            continue;
        DualNozzleSync::AmsUnit unit;
        unit.ams_id            = ams_id;
        unit.physical_extruder = BambuExtruderMap::external_spool_physical_extruder(ams_id);
        unit.slot_count        = 1;
        if (ext.is_tray_info_ready()) {
            DualNozzleSync::Tray tray;
            tray.ams_id      = ams_id;
            tray.slot_id     = 0;
            tray.color       = ext.color;
            tray.type        = ext.get_filament_type();
            tray.filament_id = ext.setting_id;
            unit.trays.push_back(tray);
        }
        s.ams.push_back(unit);
    }

    add_reported_nozzles(s, obj);
    return s;
}

std::vector<std::vector<double>> reported_nozzle_sizes(const MachineObject *obj, const std::vector<int> &physical_extruder_map, size_t extruders)
{
    std::vector<std::vector<double>> out(extruders);
    if (obj == nullptr || extruders == 0)
        return out;
    const std::vector<Nozzle> &nozzles = obj->m_nozzle_data.nozzles;
    if (obj->has_nozzle_rack()) {
        DualNozzleSync::PrinterState state;
        state.physical_extruder_map = physical_extruder_map;
        add_reported_nozzles(state, obj, true);
        return reported_available_nozzle_sizes(state, extruders);
    }
    const std::vector<Extder> &extders = obj->m_extder_data.extders;
    if (extders.empty())
        return out;
    // Without a rack: the nozzle each extruder has now. Orca #12814: on a two-extruder printer each its own, not always the first.
    for (size_t e = 0; e < extruders; ++e) {
        const Extder *used = &extders.front();
        if (extders.size() > 1 && extruders > 1) {
            const int physical = BambuExtruderMap::logical_to_physical(physical_extruder_map, int(e));
            for (const Extder &x : extders)
                if (x.id == physical)
                    used = &x;
        }
        // A nozzle without a type was not reported (P1), and a size the report left out reads 0.4.
        const bool stand_in = std::any_of(nozzles.begin(), nozzles.end(), [used](const Nozzle &n) {
            return n.id == used->nozzle_id && !n.diameter_reported;
        });
        if (used->current_nozzle_type != ntUndefine && !stand_in && NozzleInfo::diameter_known(used->current_nozzle_diameter))
            out[e] = { double(used->current_nozzle_diameter) };
    }
    return out;
}

SendNozzleCheck check_send_nozzles(const MachineObject *obj, PartPlate *plate)
{
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (obj == nullptr || plate == nullptr || bundle == nullptr)
        return {};
    // The sizes the job was sliced for are the project's, not the printer preset's.
    std::vector<double>    sliced = bundle->effective_nozzle_diameters();
    const std::vector<int> used   = plate->get_used_extruders();
    // What the plate's G-code was made with (ToolOrdering writes the grouping into the plate's Print); the project's map is only
    // the fallback, for a slice that came with the project.
    std::vector<int> map;
    if (sliced.size() == 2) {
        if (const Print *print = plate->fff_print())
            map = print->config().filament_map.values;
        if (map.size() < bundle->filament_presets.size())
            map = project_filament_map();
    }
    const auto                     sizes = reported_nozzle_sizes(obj, preset_physical_extruder_map(), sliced.size());
    const bool                     rack  = obj->has_nozzle_rack();
    const std::vector<size_t>      tools = extruders_of_used_filaments(used, map, sliced.size());
    std::vector<std::string>       slot_problems;
    if (rack) {
        DynamicPrintConfig full = bundle->full_config_for_filament_map(map);
        if (!map.empty()) // read as it was sliced, also with one or two filaments
            full.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        std::vector<unsigned int> filaments;
        for (int f : used)
            if (f >= 1)
                filaments.push_back(unsigned(f - 1));
        const std::vector<RackSlotUse> uses = rack_slots_in_use(full, filaments);
        if (!uses.empty()) {
            slot_problems = rack_slot_send_problems(full, uses, sizes);
            if (sliced.size() == 1)
                sliced.clear(); // one extruder (H3C): the slots say which size each filament prints with
        }
    }
    const SendNozzleCheck check = Slic3r::check_send_nozzles(sliced, sizes, tools, rack, slot_problems);
    if (check.level != SendNozzleCheck::Level::Ok)
        BOOST_LOG_TRIVIAL(warning) << "send: nozzle sizes " << (check.level == SendNozzleCheck::Level::Refuse ? "refused" : "differ") << ": "
                                   << describe_nozzle_size_mismatches(check.sizes) << (check.slots.empty() ? "" : ", rack slots");
    return check;
}

std::vector<wxString> send_nozzle_texts(const SendNozzleCheck &check, bool rack_printer)
{
    std::vector<wxString> out;
    if (!check.sizes.empty() && rack_printer) {
        out.push_back(wxString::Format(_L("This job was sliced for nozzle sizes the printer does not have on that extruder: %s. "
                                          "Change the nozzle sizes in the Prepare sidebar (or sync them from the printer) and slice again."),
                                       from_u8(describe_nozzle_size_mismatches(check.sizes))));
    } else if (!check.sizes.empty()) {
        wxString text = _L("Your nozzle diameter in sliced file is not consistent with memorized nozzle. If you changed your nozzle lately, please go to Device > Printer Parts to change settings.");
        for (const NozzleSizeMismatch &m : check.sizes)
            text += "\n    " + wxString::Format(_L("nozzle in preset: %.1f %s"), m.sliced, "") + "\n    " +
                    wxString::Format(_L("nozzle memorized: %.1f %s"), m.reported, "");
        out.push_back(text + "\n");
    }
    for (const std::string &slot : check.slots)
        out.push_back(from_u8(slot));
    return out;
}

DualNozzleSync::PrinterState nozzle_report_state(MachineObject *obj)
{
    DualNozzleSync::PrinterState s;
    s.physical_extruder_map = preset_physical_extruder_map();
    if (!obj)
        return s;
    s.dev_id       = obj->dev_id;
    s.dev_name     = obj->dev_name;
    s.printer_type = obj->printer_type;
    add_reported_nozzles(s, obj);
    return s;
}

size_t project_filament_count()
{
    PresetBundle *pb = wxGetApp().preset_bundle;
    return pb ? pb->filament_presets.size() : 0;
}

std::vector<int> project_filament_map()
{
    if (PresetBundle *pb = wxGetApp().preset_bundle)
        if (const auto *fm = pb->project_config.option<ConfigOptionInts>("filament_map"))
            return fm->values;
    return {};
}

std::vector<std::set<int>> plate_filaments_to_keep_off(Plater *plater, PartPlate *plate)
{
    PresetBundle *pb = wxGetApp().preset_bundle;
    if (plater == nullptr || plate == nullptr || pb == nullptr)
        return {};
    try {
        DynamicPrintConfig config = pb->full_config();
        config.apply(*plate->config());
        const auto *height = config.option<ConfigOptionFloat>("printable_height");
        // The plate's own Print may be slicing, or not have seen this plate yet; the model's flags are the shown plate's.
        Model model = plater->model();
        model.curr_plate_index = plate->get_index();
        model.update_print_volume_state(BuildVolume(plate->get_shape(), height != nullptr ? height->value : 0.));
        Print print;
        print.is_BBL_printer() = true;
        print.set_plate_index(plate->get_index());
        print.set_plate_origin(plate->get_origin());
        print.apply(model, config);
        return filaments_to_keep_off(print);
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] nozzle reach not known for the arrangement: " << e.what();
    }
    return {};
}

std::vector<DualNozzleSync::ProjectFilament> plate_filaments(PartPlate *plate)
{
    std::vector<DualNozzleSync::ProjectFilament> out;
    PresetBundle *pb = wxGetApp().preset_bundle;
    if (!plate || !pb)
        return out;
    const auto *colours = pb->project_config.option<ConfigOptionStrings>("filament_colour");
    for (int ext : plate->get_extruders(false)) {
        const int idx = ext - 1;
        if (idx < 0 || size_t(idx) >= pb->filament_presets.size())
            continue;
        DualNozzleSync::ProjectFilament f;
        f.index = idx;
        if (colours && size_t(idx) < colours->values.size())
            f.color = colours->values[size_t(idx)];
        if (const Preset *p = pb->filaments.find_preset(pb->filament_presets[size_t(idx)])) {
            f.filament_id = p->filament_id;
            if (const auto *t = p->config.option<ConfigOptionStrings>("filament_type"); t && !t->values.empty())
                f.type = t->values.front();
        }
        out.push_back(f);
    }
    return out;
}

bool persist_synced_state(const DualNozzleSync::PrinterState &state)
{
    PresetBundle *pb = wxGetApp().preset_bundle;
    if (!pb || !state.has_report)
        return false;
    const std::vector<std::string> ams   = DualNozzleSync::extruder_ams_count_strings(state, 2);
    const std::vector<std::string> stats = DualNozzleSync::project_nozzle_stats_strings(state, 2, preset_nozzle_diameters());
    bool changed = false;
    auto *ams_opt = pb->project_config.option<ConfigOptionStrings>("extruder_ams_count", true);
    if (ams_opt && ams_opt->values != ams) {
        ams_opt->values = ams;
        changed = true;
    }
    // Nozzle stats only when the printer reports its nozzles; an empty list would tell Bambu
    // Studio "no nozzles" (see BambuExport OMIT_WHEN_EMPTY).
    bool any_nozzle = false;
    for (const auto &s : stats) any_nozzle |= !s.empty();
    if (any_nozzle) {
        auto *stats_opt = pb->project_config.option<ConfigOptionStrings>("extruder_nozzle_stats", true);
        if (stats_opt && stats_opt->values != stats) {
            stats_opt->values = stats;
            changed = true;
        }
    }
    if (changed) {
        std::string a, n;
        for (const auto &s : ams) a += "[" + s + "]";
        for (const auto &s : stats) n += "[" + s + "]";
        BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] synced printer state into the project: extruder_ams_count=" << a
                                   << " extruder_nozzle_stats=" << n << " (" << state.dev_id << ")";
    }
    return changed;
}

std::string extruder_side_name(int logical_extruder) { return logical_extruder == 0 ? "Left" : "Right"; }

static std::string join_map(const std::vector<int> &m)
{
    std::string s;
    for (int v : m) s += std::to_string(v) + " ";
    return s;
}

static int s_requested_plate = -1;

void request_arrangement_dialog(int plate_index) { s_requested_plate = plate_index; }

// The printer the gate compares against: the selected two-extruder printer when it is the
// preset's model, else "no printer data" (still carrying the preset's physical extruder map).
static DualNozzleSync::PrinterState gate_printer_state()
{
    MachineObject *obj = selected_machine();
    if (obj && machine_matches_preset(obj))
        return printer_state(obj);
    DualNozzleSync::PrinterState state;
    state.physical_extruder_map = preset_physical_extruder_map();
    return state;
}

// Plate held back by allow_slice_start (index + reason), so the notification and the log line
// are pushed once and not on every automatic restart. Cleared when the plate is confirmed.
static std::string s_deferred_key;

// Plates a remote (phone / hub) request let through unconfirmed in confirm_before_slice. A remote
// Slice all slices plates 2..n after the request has returned (start_next_slice), outside its
// auto-confirm scope, so the gate would otherwise see them as automatic slices and hold them
// back. Reset by every confirm_before_slice run; each entry is used once.
static std::set<int> s_remote_approved;

static void clear_deferred_notice(Plater *plater)
{
    if (s_deferred_key.empty())
        return;
    s_deferred_key.clear();
    if (auto *nm = plater ? plater->get_notification_manager() : nullptr)
        nm->close_notification_of_type(NotificationType::DualNozzleArrangementNeeded);
}

void open_arrangement_and_reslice(Plater *plater, int plate_index, bool force)
{
    if (!plater)
        return;
    PartPlateList &list = plater->get_partplate_list();
    if (plate_index < 0 || plate_index >= list.get_plate_count())
        return;
    if (list.get_curr_plate_index() != plate_index)
        plater->select_plate(plate_index);
    if (force)
        request_arrangement_dialog(plate_index);
    plater->exit_gizmo();
    plater->update(true, true);
    wxPostEvent(plater, SimpleEvent(EVT_GLTOOLBAR_SLICE_PLATE));
}

bool allow_slice_start(Plater *plater, PartPlate *plate, bool explicit_request)
{
    if (!plater || !plate || !preset_is_dual_nozzle_bambu() || plater->only_gcode_mode() || !plate->has_printable_instances())
        return true;
    const std::vector<ProjectFilament> used = plate_filaments(plate);
    if (used.empty())
        return true;

    const DualNozzleSync::PrinterState state  = gate_printer_state();
    const Confirmation                 stored = Confirmation::deserialize(plate->dual_nozzle_confirm());
    const ConfirmReason reason      = needs_confirmation(stored, state, used, plate->get_manual_filament_map(), preset_nozzle_diameters());
    const bool          interactive = RemoteAccess::asks_for_arrangement();
    const int           idx         = plate->get_index();
    const bool          remote      = !interactive || s_remote_approved.erase(idx) > 0;
    const SliceTrigger  trigger     = remote ? SliceTrigger::Remote : (explicit_request ? SliceTrigger::User : SliceTrigger::Background);

    switch (slice_gate(reason, trigger)) {
    case SliceGate::Proceed:
        if (reason == ConfirmReason::None && s_deferred_key.rfind(std::to_string(idx) + "|", 0) == 0)
            clear_deferred_notice(plater);
        if (reason != ConfirmReason::None)
            BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] plate " << idx + 1 << ": remote slice of an unconfirmed arrangement (reason " << int(reason)
                                       << "); grouping: " << (plate->get_manual_filament_map().empty() ? "Auto For Flush" : "the last confirmed map");
        return true;

    case SliceGate::ShowDialog: {
        // A slice the user asked for that did not come through Plater::guard_before_slice_plate.
        // Do not start it; run it again as an ordinary Slice plate, whose guard opens the
        // confirmation (and slices after Confirm, or stops on Cancel).
        BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] plate " << idx + 1 << ": slice requested without a confirmed arrangement (reason "
                                   << int(reason) << "); opening the confirmation first";
        static bool s_pending = false;
        if (!s_pending) {
            s_pending = true;
            wxGetApp().CallAfter([plater, idx]() {
                s_pending = false;
                if (plater->get_partplate_list().get_curr_plate_index() == idx)
                    wxPostEvent(plater, SimpleEvent(EVT_GLTOOLBAR_SLICE_PLATE));
            });
        }
        return false;
    }

    case SliceGate::Defer: {
        const std::string key = std::to_string(idx) + "|" + std::to_string(int(reason));
        if (key != s_deferred_key) {
            s_deferred_key = key;
            BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] plate " << idx + 1 << ": automatic slice held back, the filament arrangement is not confirmed (reason "
                                       << int(reason) << (state.has_report ? ", printer synced" : ", no printer data") << ")";
            if (auto *nm = plater->get_notification_manager()) {
                nm->close_notification_of_type(NotificationType::DualNozzleArrangementNeeded);
                nm->push_notification(NotificationType::DualNozzleArrangementNeeded, NotificationManager::NotificationLevel::WarningNotificationLevel,
                                      (boost::format(_u8L("Plate %1% was not sliced: confirm which extruder prints each filament first.")) % (idx + 1)).str(),
                                      _u8L("Confirm filament arrangement"), [plater, idx](wxEvtHandler *) {
                                          wxGetApp().CallAfter([plater, idx]() { open_arrangement_and_reslice(plater, idx, false); });
                                          return true;
                                      });
            }
        }
        return false;
    }
    }
    return true;
}

// On a printer without a rack: a filament put on the left here loses the slot or size of the right rack it has on another
// printer, as in the side menu. Left alone, that choice refused the slice after the switch back.
static void forget_rack_choices_moved_left(PartPlateList &list)
{
    PresetBundle *pb = wxGetApp().preset_bundle;
    if (!pb || printer_has_nozzle_rack(pb->printer_config_with_project_sizes()) ||
        !(has_saved_filament_rack_slots(pb->project_config) || has_saved_filament_rack_sizes(pb->project_config)))
        return;
    std::vector<PlateSides> plates;
    for (int i = 0; i < list.get_plate_count(); ++i)
        if (PartPlate *plate = list.get_plate(i)) {
            PlateSides sides;
            sides.map = plate->get_manual_filament_map();
            for (const ProjectFilament &f : plate_filaments(plate))
                sides.used.push_back(f.index);
            plates.push_back(std::move(sides));
        }
    for (unsigned int f : rack_choices_given_up(saved_filament_rack_choices(pb->project_config), plates))
        if (pb->forget_filament_rack_choice(f))
            BOOST_LOG_TRIVIAL(info) << "[DualNozzle] filament " << f + 1 << " is on the left extruder: its rack slot or size is forgotten";
}

bool confirm_before_slice(Plater *plater, bool slice_all)
{
    const int requested = s_requested_plate;
    s_requested_plate   = -1;
    s_remote_approved.clear();
    if (!plater || !preset_is_dual_nozzle_bambu() || plater->only_gcode_mode())
        return true;
    PartPlateList &list = plater->get_partplate_list();

    std::vector<int> plates;
    if (slice_all) {
        for (int i = 0; i < list.get_plate_count(); ++i)
            if (PartPlate *pl = list.get_plate(i); pl && pl->has_printable_instances())
                plates.push_back(i);
    } else {
        plates.push_back(list.get_curr_plate_index());
    }

    DualNozzleSync::PrinterState state = gate_printer_state();
    const bool interactive = RemoteAccess::asks_for_arrangement();

    for (int idx : plates) {
        PartPlate *plate = list.get_plate(idx);
        if (!plate || !plate->has_printable_instances())
            continue;
        const std::vector<ProjectFilament> used = plate_filaments(plate);
        if (used.empty())
            continue;
        const Confirmation  stored = Confirmation::deserialize(plate->dual_nozzle_confirm());
        ConfirmReason reason = needs_confirmation(stored, state, used, plate->get_manual_filament_map(), preset_nozzle_diameters());
        if (idx == requested)
            reason = ConfirmReason::UserRequested;
        if (reason == ConfirmReason::None) {
            // Sliced for the printer state the arrangement was confirmed against (unsynced: none).
            plate->set_dual_nozzle_sliced_for(stored.synced ? stored.dev_id : std::string(),
                                              stored.synced ? stored.state_fp : std::string());
            if (state.has_report)
                persist_synced_state(state);
            BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] plate " << idx + 1 << ": confirmed arrangement still valid, map "
                                       << join_map(plate->get_manual_filament_map());
            continue;
        }
        if (!interactive) {
            // Nobody can answer a dialog (phone / background request). Slice with what the plate
            // has - its last confirmed map, else the automatic grouping - and say so in the log.
            BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] plate " << idx + 1 << ": remote slice without confirming the arrangement (reason "
                                       << int(reason) << "); slicing with "
                                       << (plate->get_manual_filament_map().empty() ? "automatic grouping" : "the last confirmed map");
            plate->set_dual_nozzle_sliced_for(std::string(), std::string());
            s_remote_approved.insert(idx);
            continue;
        }

        DualNozzleSliceDialog dlg(wxGetApp().mainframe, plate, idx, reason);
        if (dlg.ShowModal() != wxID_OK) {
            BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] plate " << idx + 1 << ": arrangement not confirmed, slice cancelled";
            return false;
        }
        const Arrangement  &arr     = dlg.arrangement();
        const DualNozzleSync::PrinterState &st      = dlg.printer_state();
        const std::vector<int> old_map = plate->get_manual_filament_map();
        plate->set_manual_filament_map(arr.filament_map);
        forget_rack_choices_moved_left(list);

        Confirmation c;
        c.synced       = st.has_report;
        c.dev_id       = st.has_report ? st.dev_id : std::string();
        c.state_fp     = state_fingerprint(st);
        c.filaments_fp = filaments_fingerprint(used);
        c.filament_map = arr.filament_map;
        c.trays        = arr.trays;
        plate->set_dual_nozzle_confirm(c.serialize());
        plate->set_dual_nozzle_sliced_for(c.dev_id, c.state_fp);
        if (st.has_report)
            persist_synced_state(st);
        if (old_map != arr.filament_map)
            plate->update_slice_result_valid_state(false);
        plater->set_plater_dirty(true);
        clear_deferred_notice(plater);

        std::string trays;
        for (const auto &kv : arr.trays)
            trays += "F" + std::to_string(kv.first + 1) + "->" + BambuExtruderMap::tray_display_name(kv.second.ams_id, kv.second.slot_id) + " ";
        BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] plate " << idx + 1 << " confirmed"
                                   << (c.synced ? " (synced with " + c.dev_id + ")" : std::string(" (not synced)"))
                                   << ": filament_map " << join_map(arr.filament_map) << "trays " << trays;
        if (!c.synced)
            if (auto *nm = plater->get_notification_manager())
                nm->push_notification(NotificationType::CustomNotification, NotificationManager::NotificationLevel::WarningNotificationLevel,
                                      _u8L("Slicing without printer data: the filament arrangement is not synced with a printer. "
                                           "It will be checked again when the printer is connected."));
        state = st; // the dialog may have switched printers
    }
    return true;
}

Watcher::Watcher(Plater *plater) : m_plater(plater)
{
    m_timer.SetOwner(this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent &) { check(); }, m_timer.GetId());
    m_timer.Start(2000);
}

Watcher::~Watcher() { m_timer.Stop(); }

void Watcher::check()
{
    // Project strip P4: the presets are the shown project's; a hidden project's plates are checked when it is shown.
    if (!m_plater || !m_plater->is_active_project() || !preset_is_dual_nozzle_bambu())
        return;
    MachineObject *obj   = selected_machine();
    const bool     other = obj && !machine_matches_preset(obj);
    DualNozzleSync::PrinterState   state = (obj && !other) ? printer_state(obj) : DualNozzleSync::PrinterState();
    if (other) {
        // Another model is selected: nothing sliced for this profile is for it.
        state.dev_id     = obj->dev_id;
        state.has_report = obj->is_online();
    }
    const std::string key = state.dev_id + "|" + (state.has_report ? "1" : "0") + "|" + state_fingerprint(state);
    if (key == m_last_key)
        return;
    m_last_key = key;
    if (!state.has_report)
        return; // going offline never invalidates

    PartPlateList   &list = m_plater->get_partplate_list();
    std::vector<int> invalidated;
    for (int i = 0; i < list.get_plate_count(); ++i) {
        PartPlate  *plate = list.get_plate(i);
        std::string dev, fp;
        if (!plate || !plate->is_slice_result_valid() || !plate->dual_nozzle_sliced_for(dev, fp))
            continue;
        if (!other && !slice_invalidated_by(dev, fp, state, preset_nozzle_diameters()))
            continue;
        plate->update_slice_result_valid_state(false);
        plate->clear_dual_nozzle_sliced_for();
        invalidated.push_back(i + 1);
    }
    if (invalidated.empty())
        return;
    std::string plates;
    for (int p : invalidated) plates += std::to_string(p) + " ";
    BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] selected printer " << state.dev_id << " (or its AMS/nozzle state) differs from what plates "
                               << plates << "were sliced for; marked for re-slice";
    if (MainFrame *mf = wxGetApp().mainframe)
        mf->update_slice_print_status(MainFrame::eEventSliceUpdate, true, false);
    if (auto *nm = m_plater->get_notification_manager())
        nm->push_notification(NotificationType::CustomNotification, NotificationManager::NotificationLevel::WarningNotificationLevel,
                              _u8L("The selected printer, or its spools or nozzles, changed since the last slice. "
                                   "Slice again to confirm the filament arrangement."));
}

}}} // namespace Slic3r::GUI::DualNozzle
