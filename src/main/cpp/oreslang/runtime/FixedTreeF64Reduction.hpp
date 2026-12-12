#pragma once
#include "oreslang/runtime/ParallelPartition.hpp"
#include "oreslang/runtime/SimdPairSum.hpp"
#include <cfenv>
#include <cstddef>
#include <future>
#include <limits>
#include <stdexcept>
#include <vector>

namespace atto::compute {
// Host reference only. Requires binary64, round-to-nearest, gradual underflow,
// and compilation without reassociation/fast-math. NaN payloads unspecified.
// Caller must keep input stable while it is copied. Each level joins before
// the next begins; future destruction joins even if launch/get throws.
inline double fixed_tree_sum(const std::vector<double>& values, unsigned workers, PairIsa isa=PairIsa::automatic) {
    static_assert(sizeof(double)==8 && std::numeric_limits<double>::is_iec559);
    if (workers==0 || workers>256 || std::fegetround()!=FE_TONEAREST)
        throw std::invalid_argument("invalid reduction worker count or rounding mode");
    const auto kernel=select_pair_kernel(isa);
    auto level=values;
    if (level.empty()) return 0.0;
    while (level.size()>1) {
        const auto pairs=level.size()/2;
        std::vector<double> next(pairs+level.size()%2);
        {
            std::vector<std::future<void>> jobs;
            for (unsigned w=0;w<workers;++w) {
                const auto range=parallel_partition::split(pairs,workers,w).value();
                if (range.begin==range.end) continue;
                jobs.push_back(std::async(std::launch::async,[&,range] {
                    if (std::fegetround()!=FE_TONEAREST)
                        throw std::runtime_error("worker rounding mode mismatch");
                    kernel(level.data()+2*range.begin,next.data()+range.begin,range.end-range.begin);
                }));
            }
            for (auto& job:jobs) job.get();
        }
        if (level.size()%2) next[pairs]=level.back();
        level.swap(next);
    }
    return level.front();
}
} // namespace atto::compute
