#ifndef slic3r_WorkListDispatch_hpp_
#define slic3r_WorkListDispatch_hpp_

// Work List PR 5 (tests/design_work_list_queue.md, sections 4.3 and 6.3): what a slicer instance
// needs to execute a manual Start the hub has authorised, kept free of wx so it can be tested on
// its own (tests/slic3rutils/worklist_dispatch_tests.cpp):
//
//   * the dispatch ticket's form (the hub makes it, the instance redeems it once at the hub),
//   * the send a job asks for: its options and mapping turned into the fields of a
//     RemoteSend::Request (the GUI side fills the Request from a SendPlan),
//   * the payload's sidecar: the job described the way a G-code archive record describes a send,
//     so the payload-based RemoteSend::prepare treats the queued file exactly like an archived one,
//   * how a send's end is reported back to the hub (sent / failed / lost / dry_run).
//
// Nothing here talks to a printer or to the hub.

#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace WorkListDispatch {

// A ticket: 32 lower-case hex characters, single use, made by the hub (WorkList::Store::start).
std::string new_ticket();
bool        valid_ticket(const std::string& t);

// Which send path a printer id names (the same split as RemoteSend::printer_kind_of): "sm:" ->
// snapmaker, "ph:" -> printhost, anything else a Work List accepts -> bambu.
std::string target_kind(const std::string& printer_id);

struct SendPlan
{
    std::string printer;
    std::string mode { "print" };
    std::string name;                 // the file name on the printer (the queued file's name)
    std::string mapping;              // "<filament>:<position>,..." toolheads / slots; "" = automatic
    std::string ams_mapping;          // Bambu "<filament>:<ams>-<slot>,..."; "" = automatic
    std::string unload_at_end;        // "" = as the printer preset says, "1" / "0" = this send
    int         bed_leveling { -1 }, flow_cali { -1 }, timelapse { -1 }, use_ams { -1 }, nozzle_offset_cali { -1 };
    std::map<std::string, std::string> extended; // a print host dialog's extras (Elegoo, Flashforge ...)
    bool        dry_run { false };
};

// The send a redeemed job asks for. `job` is the job as the store keeps it (WorkList::job_to_json),
// `printer` the attempt's printer, `overrides` what the person chose on the confirm sheet
// ({mapping?, ams_mapping?}): a sheet's choice wins over the job's stored mapping. The mode is
// always "print": a Start starts a print. force is never set (design 4.3).
SendPlan send_plan(const nlohmann::json& job, const std::string& printer, const nlohmann::json& overrides, bool dry_run);

// A Start's "accept_warnings": the ids of the sheet's "confirm_warnings" the person ticked. An id is 1-200 characters of
// a-z 0-9 _ . : = / , - and there are at most 8. valid_warning_ids: whether `v` is such a list (not empty).
bool valid_warning_ids(const nlohmann::json& v);
// The ids in a redeemed ticket's overrides; none when they are missing or not valid.
std::vector<std::string> accepted_warnings(const nlohmann::json& overrides);

// The queued job as a G-code archive sidecar (GcodeArchive's JSON: printer {id, kind, model},
// filaments [{index, type, colour, grams}], mode, sent_name, mapping, unload_at_end), so the
// payload-based prepare reads it the way it reads an archived record. `printer` is the target.
nlohmann::json payload_sidecar(const nlohmann::json& job, const std::string& printer);

// The word the executor reports for a send's end: "dry_run" (nothing was meant to leave the PC),
// "sent" (the printer took it), "failed" (refused before anything left the PC: the job is Failed,
// nothing to check on the printer), "lost" (it went wrong after the transfer began: the printer may
// have the job, so it is Unknown and a person has to look).
std::string outcome_word(bool ok, bool dry_run, bool transfer_started);

// PR 8: whether a send's end leaves the printer in doubt (outcome_word's `transfer_started`), from
// RemoteSend's result and the highest progress it reported:
//   * the file was uploaded, or a file already on the printer was reused (a start that failed after
//     that may still have run);
//   * a Bambu send past 5 % (its upload and start are one opaque step);
//   * `start_in_doubt`: a print host that uploads and starts in one step (Elegoo Link on a Centauri
//     Carbon 1, OctoPrint's print=true) failed after bytes went out. The Elegoo start is a Cmd 128
//     sent once the upload is in; "Start print timeout" is no proof that the printer did not start.
// Anything else (a guard that refused, nothing transferred) is "failed": nothing reached the printer.
bool send_in_doubt(const nlohmann::json& result, const std::string& kind, int max_pct);

} // namespace WorkListDispatch
} // namespace Slic3r

#endif
