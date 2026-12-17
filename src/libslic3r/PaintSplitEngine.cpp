// Paint Split engines (tests/design_paint_split_rust_worker.md P1): see PaintSplitEngine.hpp.
#include "PaintSplitEngine.hpp"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <chrono>

namespace Slic3r {

std::vector<std::shared_ptr<const PaintSplitClaim>> paint_split_builtin_claims(const PaintSplitPart& part, const PaintSplitRegion& region,
                                                                               const std::vector<int>& comps, const PaintSplitSkinParams& base,
                                                                               std::vector<double>* seconds)
{
    std::vector<std::shared_ptr<const PaintSplitClaim>> claims(comps.size());
    std::vector<double>                                 secs(comps.size(), 0.);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, comps.size(), 1), [&](const tbb::blocked_range<size_t>& rg) {
        for (size_t k = rg.begin(); k < rg.end(); ++k) {
            const auto t = std::chrono::steady_clock::now();
            // The fine claim's key must be Apply's: the cancel pointer is not part of it.
            claims[k] = std::make_shared<const PaintSplitClaim>(paint_split_nearest_cutter(part, region, comps[k], paint_split_pass_params(base, comps, k)));
            secs[k]   = std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
        }
    });
    if (seconds != nullptr)
        *seconds = std::move(secs);
    return claims;
}

namespace {

class PaintSplitBuiltinEngine : public PaintSplitEngine
{
public:
    std::string name() const override { return "built-in"; }
    PaintSplitMultiPieces split(const indexed_triangle_set& mesh, const PaintSplitRegion& region, const std::vector<int>& comps,
                                const PaintSplitSkinParams& skin, const std::vector<std::shared_ptr<const PaintSplitClaim>>& cached,
                                const PaintSplitEngineControl&) override
    {
        return paint_split_assign_nearest_multi(mesh, region, comps, skin, cached);
    }
    std::vector<std::shared_ptr<const PaintSplitClaim>> claims(const PaintSplitPart& part, const PaintSplitRegion& region,
                                                               const std::vector<int>& comps, const PaintSplitSkinParams& base,
                                                               std::vector<double>* seconds) override
    {
        return paint_split_builtin_claims(part, region, comps, base, seconds);
    }
};

} // namespace

std::shared_ptr<PaintSplitEngine> paint_split_builtin_engine()
{
    static const std::shared_ptr<PaintSplitEngine> engine = std::make_shared<PaintSplitBuiltinEngine>();
    return engine;
}

} // namespace Slic3r
