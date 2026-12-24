#ifndef slic3r_WorkListPhone_hpp_
#define slic3r_WorkListPhone_hpp_

// Work List PR 9 (tests/design_work_list_queue.md, section 8, D13): the phone's routes. The companion
// app reaches the Work List through the hub's token plane, GET/POST /r/<token>/worklist..., never
// through the loopback control plane (/hub/worklist*, X-Hub-Secret) the PC's own tab uses.
//
// What the app may do (D13): read the list and History, Hold / Release a job, move a job, remove a
// waiting / failed / cancelled job, queue a failed or cancelled one again, "Plate is clear", the
// global Paused / Running switch, and a person's Start with the confirm sheet's two ticks.
//
// What stays at the PC: the per-printer auto-start switch (rule), "Resume lane", quiet hours and the
// stagger (settings), adding a file (it names a local path), Hand off / Export, "It printed", and
// settling a job whose send is in doubt (Unknown: remove / queue again), because each of those either
// arms or un-pauses automatic starts or reaches the PC's files. The executor's own routes (ticket
// redeem, outcome, the payload path) do not exist on this plane at all (404).
//
// Everything here is pure (no wx, no network, no clock): the hub calls it from
// HubServer::handle_worklist_phone, the tests drive it directly (tests/slic3rutils/worklist_phone_tests.cpp).

#include "WorkList.hpp"
#include "WorkListStore.hpp"

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace WorkList {
namespace Phone {

// The /pair feature that says this hub serves the routes below.
constexpr const char* FEATURE = "work_list";
// Bumped when the phone plane's shapes change in a way an app must know about.
constexpr int API_VERSION = 1;

// What the app may do, by name (the list's `phone.actions`), and what it may not (`phone.pc_only`).
const std::vector<std::string>& actions();
const std::vector<std::string>& pc_only();

// A route on the token plane. `rest` is the path after "/worklist" ("" or "/" for the list).
// status 200: `route` is one the phone may use. Otherwise {status, code, text} is the refusal:
// 403 pc_only for what only the PC may do, 404 for what does not exist here (the executor's routes,
// anything unknown).
struct Gate
{
    int         status { 404 };
    std::string code { "not_found" };
    std::string text { "No such Work List route." };
    Route       route;
};
Gate route(const std::string& method, const std::string& rest);

// The body the store gets for a phone request, built from what the app sent. Only the keys the
// phone may set are copied; `by` is always "phone" (Start); `dry_run`, `instance_pid` and anything
// else the PC's tab may send are dropped. An edit may only change `hold`. status 200 = use `out`.
Reply body(Route::Kind kind, const nlohmann::json& in, nlohmann::json& out);

// Remove / queue again of a job whose send is in doubt (Unknown) is the PC's: settling it lifts the
// gate that stops automatic starts on its printer. `job` is the job the route names (nullptr when the
// hub has none: the store answers that). status 200 = allowed.
Reply job_gate(Route::Kind kind, const Job* job);

// The list as the phone sees it: the store's list (with PR 6's compat) minus what is the PC's own
// (the dry runs), plus `printers` - every printer the Work List can target, with what the app needs
// to draw a lane header (name, model, state, whether "Plate is clear" is offered now, the PC's switch
// and lane pause read-only, the plate token) - and `phone` {api, actions, pc_only}. `rows` are the
// hub's printer rows (models in one spelling). Nothing path-like, no address, no access code.
nlohmann::json list(const nlohmann::json& store_list, const nlohmann::json& rows, Time now);

} // namespace Phone
} // namespace WorkList
} // namespace Slic3r

#endif
