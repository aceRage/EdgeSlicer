#include "WorkListDispatcher.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <set>

namespace Slic3r {
namespace WorkListDispatcher {

using namespace WorkList;

bool token_usable(const PlateToken* t, Time now)
{
    if (!t || t->printer_id.empty() || t->used || t->voided) return false;
    if (t->created <= 0 || t->created > now + CLOCK_SKEW_S) return false;
    return now - t->created <= TOKEN_MAX_AGE_S;
}

// A printer the dispatcher could start `job` on once it watches it: its row is remembered, the job's
// lane includes it, its switch is on and its lane runs, a plate confirmation can still be used, and a
// Bambu printer was the selected one of the window that reported it.
static bool wld_printer_ok(const Document& d, const Job& job, const PrinterView& v, Time now)
{
    const Printer& p = v.p;
    if (!valid_target_id(p.id) || !lane_includes(job, p)) return false;
    const auto rit = d.rules.find(p.id);
    if (rit == d.rules.end() || !rit->second.auto_start || rit->second.lane_paused) return false;
    if (!auto_rollout(p)) return false;
    if (std::any_of(d.jobs.begin(), d.jobs.end(), [&](const Job& x) { return x.state == State::Unknown && x.attempt.printer == p.id; }))
        return false;
    const auto tit = d.tokens.find(p.id);
    if (!token_usable(tit == d.tokens.end() ? nullptr : &tit->second, now)) return false;
    if (p.kind == "bambu" && !p.bambu_selected_by_executor) return false;
    return true;
}

std::vector<std::string> jobs_needing_window(const Document& d, const AutoPlan& plan, const std::vector<PrinterView>& printers, Time now,
                                             int minute_of_day)
{
    std::vector<std::string> out;
    if (d.paused || in_quiet_hours(d.settings.quiet, minute_of_day)) return out;
    // In the list's order, so the signature does not depend on the plan's map.
    for (const Job& job : d.jobs) {
        const auto w = plan.waits.find(job.id);
        if (w == plan.waits.end() || w->second.reason != Block::NeedsSlicer) continue;
        if (!job.auto_start || job.hold || !is_waiting(job.state)) continue;
        if (job.not_before > 0 && now < job.not_before) continue;
        const bool any = std::any_of(printers.begin(), printers.end(), [&](const PrinterView& v) {
            // A printer-targeted job: only its printer. A pool: any printer of its model.
            if (!job.target_printer.empty() && v.p.id != job.target_printer) return false;
            return wld_printer_ok(d, job, v, now);
        });
        if (any) out.push_back(job.id);
    }
    return out;
}

std::string signature(const Document& d, const std::vector<std::string>& jobs)
{
    std::string s;
    std::set<std::string> printers;
    for (const std::string& id : jobs) {
        const auto it = std::find_if(d.jobs.begin(), d.jobs.end(), [&](const Job& j) { return j.id == id; });
        if (it == d.jobs.end()) continue;
        s += id + ";";
        if (!it->target_printer.empty()) printers.insert(it->target_printer);
        else
            for (const auto& kv : d.rules)
                if (kv.second.auto_start) printers.insert(kv.first);
    }
    if (s.empty()) return s;
    // A new plate confirmation on a printer is a new reason to try again.
    for (const std::string& p : printers) {
        const auto t = d.tokens.find(p);
        if (t != d.tokens.end() && !t->second.used && !t->second.voided) s += "|" + p + "@" + std::to_string(t->second.created);
    }
    return s;
}

bool transient_wait(Block b) { return b == Block::Stagger || b == Block::Cooldown || b == Block::DispatchBusy; }

const char* spawn_name(Spawn s)
{
    switch (s) {
    case Spawn::Yes: return "yes";
    case Spawn::Off: return "off";
    case Spawn::Unsupported: return "unsupported";
    case Spawn::NoDispatch: return "no_dispatch";
    case Spawn::WindowOpen: return "window_open";
    case Spawn::Running: return "running";
    case Spawn::Blocked: return "blocked";
    case Spawn::NothingDue: return "nothing_due";
    case Spawn::TooSoon: return "too_soon";
    case Spawn::Backoff: return "backoff";
    }
    return "off";
}

Time backoff_s(int idle_runs)
{
    if (idle_runs <= 0) return 0;
    Time t = BACKOFF_BASE_S;
    for (int i = 1; i < idle_runs && t < BACKOFF_MAX_S; ++i) t *= 2;
    return std::min(t, BACKOFF_MAX_S);
}

int next_idle_runs(int idle_runs, bool delivered) { return delivered ? 0 : std::min(idle_runs + 1, 30); }

Spawn should_spawn(const SpawnInput& in)
{
    if (!in.enabled) return Spawn::Off;
    if (!in.supported) return Spawn::Unsupported;
    if (in.dispatch_off) return Spawn::NoDispatch;
    if (in.dispatcher_alive) return Spawn::Running;
    if (in.windows > 0) return Spawn::WindowOpen;
    if (!in.blocked.empty()) return Spawn::Blocked;
    if (in.wanted.empty()) return Spawn::NothingDue;
    if (in.last_end > 0) {
        if (in.now - in.last_end < MIN_GAP_S) return Spawn::TooSoon;
        // The same jobs, the same plate confirmations, and the last runs sent nothing: wait longer
        // each time. Anything new (a job, a confirmation) is worth one more try after the gap.
        if (in.idle_runs > 0 && in.wanted == in.last_signature && in.now - in.last_end < backoff_s(in.idle_runs)) return Spawn::Backoff;
    }
    return Spawn::Yes;
}

const char* act_name(Act a)
{
    switch (a) {
    case Act::Keep: return "keep";
    case Act::Quit: return "quit";
    case Act::Kill: return "kill";
    case Act::Disown: return "disown";
    }
    return "keep";
}

Verdict life_verdict(const Life& life, const LifeInput& in)
{
    const Time age = in.now - life.spawned;
    if (!in.owned) return { Act::Disown, "a person took the window over" };
    if (age > HARD_LIMIT_S) return { Act::Kill, "past its hard time limit" };
    if (life.quit_asked > 0) {
        if (in.now - life.quit_asked > QUIT_GRACE_S) return { Act::Kill, "asked to quit and still running" };
        return { Act::Keep, "quitting" };
    }
    if (life.registered <= 0) {
        if (age > REGISTER_TIMEOUT_S) return { Act::Kill, "never came up" };
        return { Act::Keep, "starting" };
    }
    if (in.busy) return { Act::Keep, "sending" };
    if (!in.enabled) return { Act::Quit, "the setting was switched off" };
    if (in.windows > 0) return { Act::Quit, "an EdgeSlicer window is open" };
    if (in.attention) return { Act::Quit, "it needs attention" };
    if (in.memory > MEMORY_CAP_BYTES) return { Act::Quit, "memory cap" };
    if (age > MAX_LIFETIME_S) return { Act::Quit, "lifetime" };
    const Time since = in.now - std::max(life.registered, life.last_work);
    if (!in.has_work && since > IDLE_EXIT_S) return { Act::Quit, "idle" };
    return { Act::Keep, in.has_work ? "waiting for a start" : "idle" };
}

bool self_should_quit(Time uptime, bool sending, bool hidden, bool has_project)
{
    return uptime > SELF_LIMIT_S && !sending && hidden && !has_project;
}

bool setup_finished(const std::string& conf_text)
{
    const size_t end = conf_text.rfind('}');
    if (end == std::string::npos) return false;
    const nlohmann::json j = nlohmann::json::parse(conf_text.substr(0, end + 1), nullptr, false);
    if (!j.is_object() || !j.contains("firstguide") || !j["firstguide"].is_object()) return false;
    const nlohmann::json& f = j["firstguide"];
    if (!f.contains("finish")) return false;
    if (f["finish"].is_boolean()) return f["finish"].get<bool>();
    if (!f["finish"].is_string()) return false;
    const std::string v = f["finish"].get<std::string>();
    return v == "true" || v == "1";
}

std::string spawn_block(bool conf_read, bool setup_done, const std::string& attention_reason)
{
    if (!conf_read) return "EdgeSlicer's settings on this PC could not be read";
    if (!setup_done) return "EdgeSlicer's first-run setup is not finished on this PC";
    if (!attention_reason.empty()) return "the hidden EdgeSlicer needed a person (" + attention_reason + ")";
    return std::string();
}

bool takes_tickets(bool dispatcher, bool settled, bool attention) { return !dispatcher || (settled && !attention); }

} // namespace WorkListDispatcher
} // namespace Slic3r
