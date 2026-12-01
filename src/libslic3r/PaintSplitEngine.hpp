#pragma once
// Paint Split engines (tests/design_paint_split_rust_worker.md 1.1, P1): who computes Show cut's claims and Apply's
// one-pass split. The built-in engine is today's C++ code (paint_split_nearest_cutter, paint_split_assign_nearest_multi),
// unchanged; PaintSplitWorkerClient runs the same computation in the out-of-process Rust worker and falls back to the
// built-in engine when the worker fails (D3). A null engine anywhere means the built-in one, so nothing changes unless
// the gizmo hands an engine in (Preferences > Develop mode > "Paint Split: external engine").
#include "PaintSplit.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r {

// What the caller can do while an engine runs.
struct PaintSplitEngineControl
{
    std::function<bool()>                                     canceled; // polled; true = stop as soon as possible
    std::function<void(const std::string& stage, double fraction)> progress; // the worker's heartbeat (stage names: design 1.3)
};

class PaintSplitEngine
{
public:
    virtual ~PaintSplitEngine() = default;
    // "built-in" or "worker".
    virtual std::string name() const = 0;
    // One Apply: exactly paint_split_assign_nearest_multi()'s contract.
    virtual PaintSplitMultiPieces split(const indexed_triangle_set& mesh, const PaintSplitRegion& region, const std::vector<int>& comps,
                                        const PaintSplitSkinParams& skin, const std::vector<std::shared_ptr<const PaintSplitClaim>>& cached,
                                        const PaintSplitEngineControl& ctl = {}) = 0;
    // Show cut: per comps entry, the claim computed with paint_split_pass_params(base, comps, k), keyed for Apply, as
    // PaintSplitPreviewWorker computes them. base.cancel stops it (the claims then come back empty). `seconds`, when
    // given, gets each claim's time.
    virtual std::vector<std::shared_ptr<const PaintSplitClaim>> claims(const PaintSplitPart& part, const PaintSplitRegion& region,
                                                                       const std::vector<int>& comps, const PaintSplitSkinParams& base,
                                                                       std::vector<double>* seconds = nullptr) = 0;
    // What computed the last request, for the Output Log: "built-in", "worker", or "built-in (worker failed: why)".
    virtual std::string last_engine() const { return name(); }
};

// The C++ engine. Stateless; one instance serves everybody.
std::shared_ptr<PaintSplitEngine> paint_split_builtin_engine();
// Show cut's claims by the C++ engine (in parallel), what PaintSplitPreviewWorker did inline before P1.
std::vector<std::shared_ptr<const PaintSplitClaim>> paint_split_builtin_claims(const PaintSplitPart& part, const PaintSplitRegion& region,
                                                                               const std::vector<int>& comps, const PaintSplitSkinParams& base,
                                                                               std::vector<double>* seconds = nullptr);

} // namespace Slic3r
