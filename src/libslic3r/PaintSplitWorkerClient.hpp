#pragma once
// Paint Split worker client (tests/design_paint_split_rust_worker.md 1.2-1.5, P1, Windows first): the PaintSplitEngine
// that runs Show cut's claims and Apply's one-pass split in edgeslicer-paint-split(.exe), one long-lived process per
// gizmo session (D8). Control is JSON Lines over the worker's stdin/stdout, meshes are .psm files in a per-session temp
// directory (D7). On Windows the worker sits in a Job Object that kills it when EdgeSlicer goes away, even after a crash.
//
// Fallback (D3): when the worker is missing, will not start, answers another protocol, crashes, hangs (no heartbeat),
// cannot do a request (Unsupported) or breaks the output contract (a result not closed by its indices), the request is
// computed by the built-in C++ engine instead, with one log line; the request is saved to disk for replay
// (`edgeslicer-paint-split run <dir>`). A refusal (a PaintSplitError the worker answers) is returned as it is: both engines
// refuse the same input. A missing worker or a protocol mismatch switches the whole session to the built-in engine, so
// Show cut and Apply never mix engines; so do three failures in one session.
#include "PaintSplitEngine.hpp"

#include <nlohmann/json_fwd.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {

struct PaintSplitWorkerOptions
{
    std::string exe;                    // the worker executable
    std::string client_version;         // EdgeSlicer's version, logged by the worker
    int         max_threads{ 0 };       // the worker's thread pool (0 = all cores)
    double      hello_timeout_s{ 5. };  // the handshake
    double      heartbeat_timeout_s{ 30. }; // silence while a request runs that counts as a hang
    double      total_timeout_s{ 600. };    // one request at most
    double      cancel_grace_s{ 3. };       // after `cancel`, then the worker is killed
    std::vector<std::pair<std::string, std::string>> env; // extra environment (tests: PSW_FAULT)
    std::string failed_dir;             // where the last failing request is kept ("" = <temp>/edgeslicer-paintsplit-failed)
};

// "edgeslicer-paint-split.exe" on Windows, "edgeslicer-paint-split" elsewhere (D14).
const char* paint_split_worker_exe_name();

class PaintSplitWorkerClient : public PaintSplitEngine
{
public:
    explicit PaintSplitWorkerClient(PaintSplitWorkerOptions options);
    ~PaintSplitWorkerClient() override; // `bye`, then the worker is killed if it lingers; the session directory goes
    PaintSplitWorkerClient(const PaintSplitWorkerClient&)            = delete;
    PaintSplitWorkerClient& operator=(const PaintSplitWorkerClient&) = delete;

    std::string           name() const override { return "worker"; }
    PaintSplitMultiPieces split(const indexed_triangle_set& mesh, const PaintSplitRegion& region, const std::vector<int>& comps,
                                const PaintSplitSkinParams& skin, const std::vector<std::shared_ptr<const PaintSplitClaim>>& cached,
                                const PaintSplitEngineControl& ctl = {}) override;
    std::vector<std::shared_ptr<const PaintSplitClaim>> claims(const PaintSplitPart& part, const PaintSplitRegion& region,
                                                               const std::vector<int>& comps, const PaintSplitSkinParams& base,
                                                               std::vector<double>* seconds = nullptr) override;
    std::string last_engine() const override;

    // The running worker's process id (0 = none). Thread-safe (tests kill it mid-request, as a crash would).
    int         pid() const { return m_pid.load(); }
    // The session uses the built-in engine for good (worker missing, protocol mismatch, repeated failures).
    bool        disabled() const { return m_disabled.load(); }
    // How many requests fell back to the built-in engine, and where the last failing one was saved.
    int         fallbacks() const { return m_fallbacks.load(); }
    std::string last_failed_request() const;
    // The worker's last hello (engine_version, features, threads), as JSON text; empty before the handshake.
    std::string worker_hello() const;

    struct Impl;

private:
    bool read_split_result(const nlohmann::json& res, size_t n, const std::string& out_name, const nlohmann::json& req,
                           const PaintSplitRegion& region, PaintSplitMultiPieces& out);

    std::unique_ptr<Impl> m;
    std::atomic<int>      m_pid{ 0 };
    std::atomic<bool>     m_disabled{ false };
    std::atomic<int>      m_fallbacks{ 0 };
};

} // namespace Slic3r
