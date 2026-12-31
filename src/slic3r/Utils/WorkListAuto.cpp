#include "WorkListAuto.hpp"

#include <algorithm>
#include <set>

namespace Slic3r {
namespace WorkList {

using json = nlohmann::json;

PrinterView printer_view(const json& row, Time now, Time state_since)
{
    PrinterView v;
    v.p = printer_from_row(row, now);
    // A row the hub marks stale (its window did not answer this round) says nothing.
    if (row.is_object() && row.contains("stale") && !(row["stale"].is_boolean() && !row["stale"].get<bool>())) v.p.watched = false;
    v.p.state_since = state_since;
    v.loaded        = loaded_from_row(row);
    v.name          = row_name(row);
    return v;
}

// PR 8b: a Bambu AMS slot's wire, "<ams_id>-<slot_id>", both numbers, and an AMS unit - never the
// external spool holder (254 / 255), which BambuReprint's one-extruder tray list does not have.
static bool wla_ams_wire(const std::string& w)
{
    const size_t dash = w.find('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 >= w.size() || dash > 3 || w.size() - dash - 1 > 2) return false;
    for (size_t i = 0; i < w.size(); ++i)
        if (i != dash && (w[i] < '0' || w[i] > '9')) return false;
    const int ams = std::stoi(w.substr(0, dash));
    return ams >= 0 && ams < 254;
}

static const Slot* wla_slot_of(const Need& n, const Loaded& loaded)
{
    const Slot* s = nullptr;
    for (const Slot& x : loaded.slots)
        if (x.label == n.slot) {
            if (s) return nullptr; // two slots of one name: not a fact
            s = &x;
        }
    return s;
}

std::string verified_mapping(const Report& r, const Loaded& loaded)
{
    if (!loaded.known || (loaded.kind != "toolheads" && loaded.kind != "ams") || r.filament != Check::Ok || r.needs.empty())
        return std::string();
    std::string out;
    std::set<int> seen;
    for (const Need& n : r.needs) {
        if (n.verdict != "ok" || n.slot.empty() || n.index < 0 || !seen.insert(n.index).second) return std::string();
        const Slot* s = wla_slot_of(n, loaded);
        if (!s || !s->loaded || s->wire.empty()) return std::string();
        if (loaded.kind == "ams") {
            if (!wla_ams_wire(s->wire) || s->type.empty()) return std::string();
        } else {
            for (char c : s->wire)
                if (c < '0' || c > '9') return std::string();
        }
        if (!out.empty()) out += ",";
        out += std::to_string(n.index) + ":" + s->wire;
    }
    return out;
}

json verified_slots(const Report& r, const Loaded& loaded)
{
    json out = json::array();
    if (verified_mapping(r, loaded).empty()) return out;
    for (const Need& n : r.needs) {
        const Slot* s = wla_slot_of(n, loaded);
        if (!s) return json::array();
        out.push_back({ { "index", n.index }, { "wire", s->wire }, { "type", s->type }, { "colour", s->colour } });
    }
    return out;
}

AutoPlan plan_auto(const Document& d, const std::vector<PrinterView>& printers, const Context& ctx)
{
    AutoPlan plan;
    auto     auto_waiting = [](const Job& j) { return j.auto_start && is_waiting(j.state) && !j.hold; };
    // The first reason a job got (printer order); a pool job keeps the first printer's word.
    auto note = [&](const Job& j, Block b, const std::string& printer) {
        if (!auto_waiting(j) || b == Block::None) return;
        if (plan.waits.find(j.id) == plan.waits.end()) plan.waits[j.id] = AutoWait{ b, printer };
    };
    int                                best_index = -1;
    std::map<std::string, std::string> mappings; // job id -> verified mapping, per printer below
    std::map<std::string, json>        verified; // job id + printer -> the Bambu slots verified (PR 8b)
    std::map<std::string, bool>        is_bambu; // printer id -> a Bambu row
    std::vector<std::pair<int, std::string>> would_start; // (job index, printer)

    for (const PrinterView& v : printers) {
        const Printer& p = v.p;
        if (!valid_target_id(p.id)) continue;
        const auto rit  = d.rules.find(p.id);
        const Rule rule = rit == d.rules.end() ? Rule() : rit->second;
        const auto tit  = d.tokens.find(p.id);
        const PlateToken* token = tit == d.tokens.end() ? nullptr : &tit->second;
        // A send in doubt on this printer (an interrupted or lost send): nothing starts by itself
        // until a person looked at the printer and resolved the job.
        const bool doubt = std::any_of(d.jobs.begin(), d.jobs.end(), [&](const Job& x) { return x.state == State::Unknown && x.attempt.printer == p.id; });
        std::set<std::string> evaluated;
        std::map<std::string, std::string> lane_mappings;
        std::map<std::string, json>        lane_verified;
        auto eval = [&](const Job& j) -> Decision {
            evaluated.insert(j.id);
            if (doubt) {
                note(j, Block::NeedsAttention, p.id);
                return Decision::no(Block::NeedsAttention);
            }
            const Report r   = check_job(j, p, v.loaded, v.name);
            Decision     dec = decide(j, p, rule, token, r.compat(), ctx, Trigger::Auto);
            if (dec.start) {
                // A fixed mapping was checked slot by slot (check_job); an automatic one is sent as
                // the slots the check found, so the send cannot pick another colour of the type.
                const bool fixed = j.mapping.is_object() || j.mapping.is_array();
                if (p.kind == "bambu") {
                    // PR 8b: AMS slots, fixed or automatic, are sent as the slots the check verified
                    // (ams_mapping), and the executor compares each with the live AMS once more
                    // (`verified`: the type and colour seen here) before anything leaves the PC.
                    const std::string m = v.loaded.kind == "ams" && p.bambu_full_report ? verified_mapping(r, v.loaded) : std::string();
                    if (m.empty()) dec = Decision::no(Block::FilamentNotChecked);
                    else {
                        lane_mappings[j.id]  = m;
                        lane_verified[j.id] = verified_slots(r, v.loaded);
                    }
                } else if (!fixed) {
                    const std::string m = verified_mapping(r, v.loaded);
                    if (m.empty() || v.loaded.kind != "toolheads") dec = Decision::no(Block::FilamentNotChecked);
                    else lane_mappings[j.id] = m;
                } else if (!v.loaded.known || v.loaded.kind != "toolheads") {
                    dec = Decision::no(Block::FilamentNotChecked);
                }
            }
            if (!dec.start) note(j, dec.reason, p.id);
            return dec;
        };
        Block     stopped = Block::None;
        const int idx     = pick_candidate(d.jobs, p, eval, &stopped);
        // The jobs of this lane the walk never reached wait on whatever stopped it.
        for (const Job& j : d.jobs)
            if (lane_includes(j, p) && auto_waiting(j) && !evaluated.count(j.id) && (idx < 0 || j.id != d.jobs[(size_t) idx].id))
                note(j, stopped == Block::None ? Block::PrinterBusy : stopped, p.id);
        if (idx >= 0) {
            would_start.emplace_back(idx, p.id);
            const std::string& jid = d.jobs[(size_t) idx].id;
            if (lane_mappings.count(jid)) mappings[jid + "\n" + p.id] = lane_mappings[jid];
            if (lane_verified.count(jid)) verified[jid + "\n" + p.id] = lane_verified[jid];
            is_bambu[p.id] = p.kind == "bambu";
            if (best_index < 0 || idx < best_index) {
                best_index        = idx;
                plan.has_pick     = true;
                plan.pick.job_id  = jid;
                plan.pick.printer = p.id;
            }
        }
    }
    if (plan.has_pick) {
        const auto m = mappings.find(plan.pick.job_id + "\n" + plan.pick.printer);
        if (m != mappings.end()) plan.pick.overrides[is_bambu[plan.pick.printer] ? "ams_mapping" : "mapping"] = m->second;
        const auto vf = verified.find(plan.pick.job_id + "\n" + plan.pick.printer);
        if (vf != verified.end()) plan.pick.overrides["verified"] = vf->second;
        plan.waits.erase(plan.pick.job_id);
        // One start per tick: the others that could go wait for the next one.
        for (const auto& w : would_start)
            if (d.jobs[(size_t) w.first].id != plan.pick.job_id) plan.waits[d.jobs[(size_t) w.first].id] = AutoWait{ Block::DispatchBusy, w.second };
    }
    // Jobs no printer row reached: the printer is not known right now, or none of the model is set up.
    for (const Job& j : d.jobs) {
        if (!auto_waiting(j) || plan.waits.count(j.id) || (plan.has_pick && j.id == plan.pick.job_id)) continue;
        plan.waits[j.id] = AutoWait{ is_pool(j) ? Block::NoPrinterOfModel : Block::StatusUnknown, j.target_printer };
    }
    return plan;
}

bool reason_notifies(Block b)
{
    switch (b) {
    case Block::PlateNotCleared:
    case Block::FilamentMismatch:
    case Block::FilamentNotChecked:
    case Block::NozzleMismatch:
    case Block::NozzleNotChecked:
    case Block::ModelMismatch:
    case Block::NoPrinterOfModel:
    case Block::NeedsSlicer:
    case Block::LanePaused:
    case Block::NotSelected:
    case Block::NeedsAttention: return true;
    default: return false;
    }
}

bool should_notify(Block last, Block now_reason) { return reason_notifies(now_reason) && now_reason != last; }

std::string wait_text(Block b, const std::string& name)
{
    const std::string n = name.empty() ? std::string("the printer") : name;
    switch (b) {
    case Block::PlateNotCleared: return "Waiting: confirm the plate is clear on " + n + ".";
    case Block::FilamentMismatch: return "Blocked: the filament loaded in " + n + " does not match this job.";
    case Block::FilamentNotChecked: return "Waiting for a person: the filament on " + n + " could not be checked, so it does not start by itself.";
    case Block::NozzleMismatch: return "Blocked: the nozzle in " + n + " does not match this job.";
    case Block::NozzleNotChecked: return "Waiting for a person: the nozzle on " + n + " could not be checked, so it does not start by itself.";
    case Block::ModelMismatch: return "Blocked: this file was sliced for another printer model.";
    case Block::NoPrinterOfModel: return "Waiting: no printer of this model is set up or reporting.";
    case Block::NeedsSlicer: return "Waiting: an EdgeSlicer window must be open on this PC to send it.";
    case Block::LanePaused: return "Waiting: " + n + "'s lane is paused after a failed, cancelled or doubtful print. Check it, then resume the lane.";
    case Block::NeedsAttention: return "Waiting for a person: " + n + " has a job whose send is in doubt, or reports an error.";
    case Block::PrinterBusy: return "Waiting: " + n + " is busy.";
    case Block::PrinterOffline: return "Waiting: " + n + " is offline.";
    case Block::StatusUnknown: return "Waiting: " + n + "'s status is not known right now.";
    case Block::NotBefore: return "Waiting for its start time.";
    case Block::QuietHours: return "Waiting: quiet hours.";
    case Block::WorkListPaused: return "Waiting: the Work List is paused.";
    case Block::AutoStartOff: return "Waiting: automatic start is off for " + n + ".";
    case Block::ManualOnly: return n + " can only be started by hand in this version.";
    case Block::NotSelected:
        return "Waiting for a person: " + n + " is not the selected printer of an open EdgeSlicer window (Device tab), so the Work "
               "List does not send to it by itself.";
    case Block::ManualStart: return "Waiting behind a job that starts by hand.";
    case Block::DispatchBusy: return "Waiting: another job is being sent.";
    case Block::Stagger: return "Waiting a moment after the last start.";
    case Block::Cooldown: return "Waiting a minute after " + n + " finished.";
    case Block::OnHold: return "On hold.";
    default: return "Waiting.";
    }
}

} // namespace WorkList
} // namespace Slic3r
