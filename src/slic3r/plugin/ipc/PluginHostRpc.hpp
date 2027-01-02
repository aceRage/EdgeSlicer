#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r {
class Model;
}

namespace Slic3r::plugin_ipc {

struct HostCall
{
    std::string    plugin_key;
    std::string    capability;
    std::string    method;
    nlohmann::json args = nlohmann::json::object();
    // D3: set while EdgeSlicer waits for the helper to import this plugin. Only then may the
    // helper forward the plugin's permission request (plugin.request_permissions).
    bool           during_load = false;
    // Which helper process asked (a new number per spawn). Windows a hosted plugin opens are
    // tagged with it, so their events never reach a later helper.
    std::uint64_t  helper_generation = 0;
    // True once EdgeSlicer cancelled the request this call belongs to (or is shutting down). A
    // host call that waits on something outside EdgeSlicer (the localhost relay) polls it.
    std::function<bool()> cancelled;
    // Milliseconds left before EdgeSlicer gives up on the request this call belongs to (-1: no
    // limit). A lifecycle or window event allows 10 s; the localhost relay stays inside it so a
    // slow local service fails that request instead of getting the helper reset.
    int                   remaining_ms = -1;
    // False while a slicing step runs (the UI thread may be waiting for it): a call that would
    // wait on the person (host.plater.import_files) is refused instead.
    bool                  may_block_on_ui = true;
    // Set by EdgeSlicer from the helper's spec (SandboxSpec::unconfined), never from the helper's
    // message: the user chose "Run without the sandbox" for this plugin. Consent questions are then
    // treated as answered (design 2.5); explicit "turned off" choices and content checks stay.
    bool                  unconfined      = false;
    // The helper process that asked (HANDLE, owned by the client; nullptr off Windows) and the folders
    // the user allowed but Windows could not open to its sandbox. Both from this side's records.
    void*                    helper_process = nullptr;
    std::vector<std::string> left_out;
};

struct HostResult
{
    bool           ok = false;
    nlohmann::json value;
    std::string    error;
};

// Edge-side handler for a child `host_call`. Applies Phase 5 trust and Phase 4 grants
// here; the child is not trusted to have checked them. Unknown methods are denied.
// Never returns UltraNet `{data_dir}/plugins` paths or secrets.
HostResult handle_host_call(const HostCall& call);

// Every method name handle_host_call accepts (its allow-list plus the UI bridge), sorted. Tests pin
// the exact set: none of them may change trust, grants or preferences, so a sandboxed plugin can
// never switch its own sandbox mode through the host.
std::vector<std::string> host_rpc_methods_for_testing();

} // namespace Slic3r::plugin_ipc
