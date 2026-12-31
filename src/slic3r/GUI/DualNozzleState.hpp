#pragma once

// GUI glue for Bambu's two-extruder printers (H2D, H2D Pro, H2C, X2D): turns the live
// MachineObject and the project into the plain data DualNozzleSync works on, and keeps the
// synced printer state in the project config.

#include "libslic3r/BambuDualNozzleSync.hpp"
#include "libslic3r/NozzleOverride.hpp" // SendNozzleCheck

#include <wx/event.h>
#include <wx/timer.h>

#include <set>
#include <string>
#include <vector>

namespace Slic3r {
class MachineObject;
namespace GUI {
class PartPlate;
class Plater;
namespace DualNozzle {

// The edited printer preset is a Bambu (BBL vendor) printer with two extruders of distinct
// variants - the printers that group filaments per extruder. Derived from the profile, not a
// model list.
bool preset_is_dual_nozzle_bambu();

std::vector<int>    preset_physical_extruder_map();
std::vector<double> preset_nozzle_diameters();

// The machine selected in the Device tab when it is a two-extruder printer, else nullptr.
MachineObject *selected_machine();
// A pretend printer (PretendPrinter.hpp) is never what a plate is arranged for: its serial would go into the project. Only a
// test copy started with SNORCA_PRETEND_ARRANGE=1 takes it, to check the arrangement window without a printer.
bool left_out_of_arrangement(const MachineObject *obj);
// Whether obj is the model the edited preset is for (BambuStudio get_machine_sync_status).
bool machine_matches_preset(MachineObject *obj);

// Snapshot of obj (nullptr or offline: has_report = false). Only loaded, identified trays; each
// extruder's external spool holder is a one-slot unit of its own (ams id 254 / 255).
DualNozzleSync::PrinterState printer_state(MachineObject *obj);
// Only the nozzles obj reports (mounted and rack), on any printer: printer_state() leaves them out on a single-extruder one,
// so an H3C's nine-slot rack never reached "Sync from printer" (owner bug 2026-11-07). has_report stays false.
DualNozzleSync::PrinterState nozzle_report_state(MachineObject *obj);
// The nozzles obj reports, appended to s (no app needed; the part of nozzle_report_state() tests can run headless).
void add_reported_nozzles(DualNozzleSync::PrinterState &s, const MachineObject *obj, bool known_sizes = false);

// Per logical extruder (of `extruders`) the nozzle sizes obj reports, the mounted one first, on a printer with a nozzle rack
// the rack's too; empty where it reported none. `physical_extruder_map`: the job's. No app needed.
std::vector<std::vector<double>> reported_nozzle_sizes(const MachineObject *obj, const std::vector<int> &physical_extruder_map, size_t extruders);
// The nozzle sizes the sliced plate prints with against those (check_send_nozzles()), rack slots included: what the send
// dialog, "send to several printers" and a phone or hub send of a plate all ask. The plate need not be the current one.
SendNozzleCheck check_send_nozzles(const MachineObject *obj, PartPlate *plate);
// The finding in the words of the send dialogs, translated; empty when the level is Ok. `rack_printer`: obj has a nozzle rack.
std::vector<wxString> send_nozzle_texts(const SendNozzleCheck &check, bool rack_printer);

// Filaments printed on the plate, with the project's colours and filament types.
std::vector<DualNozzleSync::ProjectFilament> plate_filaments(PartPlate *plate);
// Per logical extruder, the filaments its nozzle should not get on this plate, because it does not reach what they print
// (Slic3r::filaments_to_keep_off). Applies the plate to a print of its own. Empty when that fails.
std::vector<std::set<int>> plate_filaments_to_keep_off(Plater *plater, PartPlate *plate);
size_t           project_filament_count();
std::vector<int> project_filament_map(); // project_config filament_map (1-based)

// BambuStudio Sidebar::sync_extruder_list for the parts this fork keeps: writes
// extruder_ams_count and extruder_nozzle_stats into the project config (so slice, 3MF and
// Export Bambu 3MF carry them). Returns true when a value changed.
bool persist_synced_state(const DualNozzleSync::PrinterState &state);

// "Left" / "Right" for logical extruder 0 / 1.
std::string extruder_side_name(int logical_extruder);

// The pre-slice gate (BambuStudio Plater::priv::check_ams_status_impl, Plater.cpp:17049-17140,
// reworked into a confirmation): for each plate about to be sliced whose arrangement was never
// confirmed or whose printer / printer state / filaments changed since, shows
// DualNozzleSliceDialog and stores the result on the plate (manual filament_map, confirmation
// record) and the synced printer state in the project. Returns false when the user cancels.
// No-op (true) for every printer that is not a Bambu two-extruder printer. A remote (phone) slice
// never waits for a dialog: it slices with the stored or automatic arrangement and logs it.
bool confirm_before_slice(Plater *plater, bool slice_all);
// Makes the next confirm_before_slice show the dialog for this plate even when its arrangement
// is still valid (the Slice menu's "Filament arrangement..." entry; BambuStudio opens its
// grouping dialog from a plate icon instead).
void request_arrangement_dialog(int plate_index);
// request_arrangement_dialog + slice that plate (Slice menu "Filament arrangement...", the send
// dialog's "Change filament arrangement..." link). Works on an already sliced plate too: the
// dialog opens, and a changed arrangement invalidates the slice so it is redone.
// force = false only slices the plate: the confirmation still opens when the plate needs it
// (the "confirm to slice" notification uses that, so the dialog explains why).
void open_arrangement_and_reslice(Plater *plater, int plate_index, bool force = true);

// The last line of defence, called by Plater::priv::restart_background_process right before a
// slice of `plate` actually starts, whatever started it. confirm_before_slice only runs on the
// paths that call Plater::guard_before_slice_*; everything else (automatic re-slice after an
// edit, an export that needs a slice first, a direct reslice) used to slice an unconfirmed
// plate with Auto For Flush, silently. Returns true to let the slice start. For an unconfirmed
// plate (DualNozzleSync::slice_gate): a user-started slice (explicit_request) is turned into a
// normal guarded Slice plate so the confirmation opens; an automatic one is held back and a
// "Confirm filament arrangement" notification offers the dialog; a remote / hidden-instance
// slice goes ahead with the stored or automatic grouping and says so in the log.
bool allow_slice_start(Plater *plater, PartPlate *plate, bool explicit_request);

// Watches the selected printer; when it changes, or its AMS / nozzle state changes materially,
// every plate sliced for a different printer or state is marked dirty so Slice re-enables and
// the confirmation runs again.
class Watcher : public wxEvtHandler
{
public:
    explicit Watcher(Plater *plater);
    ~Watcher() override;
    // One check, also used by the timer.
    void check();

private:
    Plater     *m_plater;
    wxTimer     m_timer;
    std::string m_last_key;
};

}}} // namespace Slic3r::GUI::DualNozzle
